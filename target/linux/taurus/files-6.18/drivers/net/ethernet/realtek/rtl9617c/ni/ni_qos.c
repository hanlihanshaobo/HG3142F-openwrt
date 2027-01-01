// SPDX-License-Identifier: GPL-2.0-or-later
#include <linux/bitfield.h>
#include <linux/debugfs.h>
#include <linux/ethtool.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/netdevice.h>
#include <linux/phy.h>
#include <linux/phylink.h>
#include <linux/rcupdate.h>
#include <linux/rtnetlink.h>
#include <linux/seq_file.h>
#include <net/flow_offload.h>
#include <net/pkt_cls.h>
#include <net/pkt_sched.h>
#include <net/sch_generic.h>

#include "../rtl9617c_regs.h"
#include "fe/fe.h"
#include "ni.h"
#include "ni_ext.h"

#define NI_MAX_PORT_SLOTS		7
#define NI_POL_PORT_SLOTS		8	/* ports 0..6 Ethernet + port 7 PON */
#define NI_VOQ_NUM			8

/* NI_HV_PT_RXMAC_CFG / TXMAC_CFG flow-control fields */
#define PT_RXMAC_FC_TO_TX_EN		BIT(12)
#define PT_RXMAC_PFC_DISABLE		BIT(13)
#define PT_TXMAC_PFC_DISABLE		BIT(14)
#define PT_TXMAC_PAU_SEL_MASK		GENMASK(16, 15)
#define PT_TXMAC_BKPRS_EN		BIT(18)
#define PT_TXMAC_AUTO_XON		BIT(26)

/* NI_HV_GLB_RXMUX_PORTn_FC_THRESHOLD_CFG & XGE6_RXPAUSE_CFG */
#define RXMUX_FC_THRSH_SDK_DFT		(FIELD_PREP(GENMASK(19, 10), 130) | \
					 FIELD_PREP(GENMASK(9, 0), 10))
#define XGE6_RXPAUSE_THRSH_DFT		(FIELD_PREP(GENMASK(19, 10), 300) | \
					 FIELD_PREP(GENMASK(9, 0), 100))

/* NI_HV_GLB_XGE6_FLOW_CONTROL_CFG */
#define XGE6_FC_QBB_TX_EN		BIT(0)
#define XGE6_FC_QBB_RX_EN		BIT(1)
#define XGE6_FC_PAU_TX_EN		BIT(2)
#define XGE6_FC_PAU_RX_EN		BIT(3)
#define XGE6_FC_RX_PAUSEREQ_SEL		BIT(30)
#define XGE6_FC_TE_PAUSEREQ_SEL		BIT(31)

/* NI_HV_XGE_MAC_CFG_RX / CFG_TX */
#define XGE_CFG1_PAUSE_TERM		BIT(4)
#define XGE_CFG1_PAUSE_EXTRACT		BIT(5)
#define XGE_CFGTX_PAUSE_REQ_EN		BIT(4)
#define XGE_CFGTX_PAUSE_AUTO_XON	BIT(5)

/* NI_HV_PT_EEE_LPI_CFG0 */
#define EEE_LPI_TX_EN			BIT(0)
#define EEE_LPI_STOP_TXCLK		BIT(2)
#define EEE_LPI_TXFIFO_EMPTY_MASK	GENMASK(31, 12)
#define EEE_LPI_TXFIFO_EMPTY_DFT	0x01387U

/* L2TE / L3TE / L2TM indirect access helpers */
#define L2TE_ACC_BUSY			BIT(31)
#define L2TE_ACC_RBW_WRITE		BIT(30)

/*
 * Port shaper TBC state (DATA1[7:6], verified against vendor ca-rtk.ko
 * dal_rtl8277c_rate_portEgrBandwidthCtrlRate_set/get):
 *   0 = disabled (unlimited), 2 = active token-bucket shaping.
 */
#define TE_SHP_STATE_DISABLE		0U
#define TE_SHP_STATE_ENABLE		2U
#define TE_SHP_STATE_MASK		GENMASK(7, 6)
#define TE_SHP_TBC_MASK			GENMASK(29, 9)
#define TE_SHP_IPG_ETH_BYTES		20U

#define POL_CTRL0_TYPE_MASK		GENMASK(2, 0)
#define POL_CTRL0_PPS_MODE		BIT(4)
#define POL_CTRL0_IPG_MASK		GENMASK(10, 6)
#define POL_CTRL0_UPDATE_MODE		BIT(13)

struct rtl_ni_pon_pol_ctx {
	struct rtl9617c_ni *ni;
};

struct rtl_ni_qos_state {
	unsigned long police_cookie[NI_POL_PORT_SLOTS];
	bool police_active[NI_POL_PORT_SLOTS];
	struct rtl_ni_pon_pol_ctx pon_pol;
	u32 tbf_handle[NI_MAX_PORT_SLOTS];
	u32 ets_handle[NI_MAX_PORT_SLOTS];
	u32 ets_parent[NI_MAX_PORT_SLOTS];
};

static struct rtl_ni_qos_state qos_st;

static int l2te_wait_clear(struct rtl9617c_ni *ni, u32 reg)
{
	int retries = 10000;

	while (rtl_ni_read(ni, reg) & L2TE_ACC_BUSY) {
		if (!--retries)
			return -ETIMEDOUT;
		cpu_relax();
	}

	return 0;
}

void rtl_ni_fc_ext_init(struct rtl9617c_ni *ni)
{
	unsigned int i;

	if (!ni)
		return;

	/* Note: L2TE_CB_GLB_THRSH (0x2dcc) & L2TE_FC_GLB_TIMER (0x2914) stay
	 * at ni_main.c DEEPQ / GLB_TIMER settings.
	 * Program all 5 GE/SerDes ports (0..4, covering TYFZA1 2.5G on port 4)
	 * as well as XGE6 (PT1500-H10 2.5G on port 6).
	 */
	for (i = 0; i < RTL_NI_GE_PORTS; i++)
		rtl_ni_write(ni, RTL_NI_RXMUX_FC_THRSH(i),
			     RXMUX_FC_THRSH_SDK_DFT);

	rtl_ni_write(ni, RTL_NI_XGE6_RXPAUSE_CFG, XGE6_RXPAUSE_THRSH_DFT);
}

static void rtl_ni_ge_set_pause_quanta(struct rtl9617c_ni *ni, unsigned int id,
				       bool tx_pause)
{
	u32 val = tx_pause ? 0xffffffffU : 0U;
	unsigned int k;

	for (k = 0; k < 4; k++)
		rtl_ni_write(ni, RTL_NI_PORT_PFC_QUANTA(id, k), val);
}

static void rtl_ni_ge_apply_eee_hw(struct rtl9617c_ni *ni, unsigned int id,
				   bool enable, u32 timer_us)
{
	u32 cnt, val;

	if (!rtl_ni_is_ge(id))
		return;

	cnt = timer_us ? min_t(u32, timer_us * 125U, 0xfffffU) :
			 EEE_LPI_TXFIFO_EMPTY_DFT;
	val = (enable ? (EEE_LPI_TX_EN | EEE_LPI_STOP_TXCLK) : 0U) |
	      FIELD_PREP(EEE_LPI_TXFIFO_EMPTY_MASK, cnt);

	rtl_ni_rmw(ni, RTL_NI_PORT_EEE_LPI_CFG0(id),
		   EEE_LPI_TX_EN | EEE_LPI_STOP_TXCLK |
		   EEE_LPI_TXFIFO_EMPTY_MASK,
		   val);
}

void rtl_ni_port_fc_ext_set(struct rtl9617c_ni_port *port, bool tx_pause,
			    bool rx_pause)
{
	struct rtl9617c_ni *ni = port->ni;
	struct net_device *dev = port->dev;
	bool half_duplex = false;

	if (dev && dev->phydev && dev->phydev->link &&
	    dev->phydev->duplex == DUPLEX_HALF)
		half_duplex = true;

	if (rtl_ni_is_ge(port->id)) {
		rtl_ni_rmw(ni, RTL_NI_PORT_RX(port->id),
			   PT_RXMAC_FC_TO_TX_EN | PT_RXMAC_PFC_DISABLE,
			   (rx_pause ? PT_RXMAC_FC_TO_TX_EN : 0U) |
			   PT_RXMAC_PFC_DISABLE);

		rtl_ni_rmw(ni, RTL_NI_PORT_TX(port->id),
			   PT_TXMAC_PFC_DISABLE | PT_TXMAC_PAU_SEL_MASK |
			   PT_TXMAC_BKPRS_EN | PT_TXMAC_AUTO_XON,
			   PT_TXMAC_PFC_DISABLE |
			   FIELD_PREP(PT_TXMAC_PAU_SEL_MASK, tx_pause ? 2 : 0) |
			   (half_duplex ? PT_TXMAC_BKPRS_EN : 0U) |
			   (tx_pause ? PT_TXMAC_AUTO_XON : 0U));

		rtl_ni_ge_set_pause_quanta(ni, port->id, tx_pause);
		return;
	}

	if (port->id == RTL_NI_PORT_P6) {
		rtl_ni_rmw(ni, RTL_NI_XGE6_FC_CFG,
			   XGE6_FC_QBB_TX_EN | XGE6_FC_QBB_RX_EN |
			   XGE6_FC_PAU_TX_EN | XGE6_FC_PAU_RX_EN |
			   XGE6_FC_RX_PAUSEREQ_SEL | XGE6_FC_TE_PAUSEREQ_SEL,
			   (tx_pause ? XGE6_FC_PAU_TX_EN : 0U) |
			   (rx_pause ? XGE6_FC_PAU_RX_EN : 0U) |
			   XGE6_FC_RX_PAUSEREQ_SEL | XGE6_FC_TE_PAUSEREQ_SEL);

		rtl_ni_rmw(ni, RTL_NI_XGE_MAC_CFG_RX,
			   XGE_CFG1_PAUSE_TERM | XGE_CFG1_PAUSE_EXTRACT,
			   rx_pause ? (XGE_CFG1_PAUSE_TERM |
				       XGE_CFG1_PAUSE_EXTRACT) : 0U);

		rtl_ni_rmw(ni, RTL_NI_XGE_MAC_CFG_TX,
			   XGE_CFGTX_PAUSE_REQ_EN | XGE_CFGTX_PAUSE_AUTO_XON,
			   tx_pause ? (XGE_CFGTX_PAUSE_REQ_EN |
				       XGE_CFGTX_PAUSE_AUTO_XON) : 0U);
	}
}

int rtl_ni_eee_get(struct net_device *dev, struct ethtool_keee *eee)
{
	struct rtl9617c_ni_port *port = netdev_priv(dev);

	return phylink_ethtool_get_eee(port->phylink, eee);
}

int rtl_ni_eee_set(struct net_device *dev, struct ethtool_keee *eee)
{
	struct rtl9617c_ni_port *port = netdev_priv(dev);

	return phylink_ethtool_set_eee(port->phylink, eee);
}

int rtl_ni_mac_enable_tx_lpi(struct phylink_config *config, u32 timer,
			     bool tx_clk_stop)
{
	struct rtl9617c_ni_port *port;

	if (!config || config->type != PHYLINK_NETDEV || !config->dev)
		return 0;

	port = netdev_priv(to_net_dev(config->dev));
	rtl_ni_ge_apply_eee_hw(port->ni, port->id, true, timer);

	return 0;
}

void rtl_ni_mac_disable_tx_lpi(struct phylink_config *config)
{
	struct rtl9617c_ni_port *port;

	if (!config || config->type != PHYLINK_NETDEV || !config->dev)
		return;

	port = netdev_priv(to_net_dev(config->dev));
	rtl_ni_ge_apply_eee_hw(port->ni, port->id, false, 0);
}

static void te_shaper_pack_words(bool enable, u64 rate_kbps, u32 burst_bytes,
				 u32 old_data1, u32 *data0_out, u32 *data1_out)
{
	u32 rate_m = 0, rate_k = 0, min_bs, bs;
	u32 tbc = 0;

	if (enable) {
		rate_kbps = clamp_t(u64, rate_kbps, 1ULL, 65535999ULL);
		rate_m = div_u64(rate_kbps, 1000ULL);
		rate_k = (u32)(rate_kbps - (u64)rate_m * 1000ULL);
		min_bs = max_t(u32, 1U, (rate_m + 511U) >> 9);
		bs = clamp_t(u32, DIV_ROUND_UP(burst_bytes ?: 65536U, 256U),
			     min_bs, 0xfffU);
		if (FIELD_GET(TE_SHP_STATE_MASK, old_data1) ==
		    TE_SHP_STATE_ENABLE)
			tbc = old_data1 & TE_SHP_TBC_MASK;
	} else {
		bs = 16U;
	}

	*data0_out = (rate_k & 0x3ffU) | ((rate_m & 0xffffU) << 10) |
		     ((bs & 0x3fU) << 26);
	*data1_out = ((bs >> 6) & 0x3fU) |
		     FIELD_PREP(TE_SHP_STATE_MASK,
				enable ? TE_SHP_STATE_ENABLE :
					 TE_SHP_STATE_DISABLE) |
		     tbc;
}

static int l2te_port_shaper_read_locked(struct rtl9617c_ni *ni,
					unsigned int port_id,
					u32 *data0, u32 *data1)
{
	int ret;

	if (port_id > 15)
		return -EINVAL;

	ret = l2te_wait_clear(ni, RTL_L2TE_SHP_PORT_ACCESS);
	if (ret)
		return ret;

	rtl_ni_write(ni, RTL_L2TE_SHP_PORT_ACCESS,
		     L2TE_ACC_BUSY | (port_id & 0xfU));
	ret = l2te_wait_clear(ni, RTL_L2TE_SHP_PORT_ACCESS);
	if (ret)
		return ret;

	*data0 = rtl_ni_read(ni, RTL_L2TE_SHP_PORT_DATA0);
	*data1 = rtl_ni_read(ni, RTL_L2TE_SHP_PORT_DATA1);
	return 0;
}

static int l2te_port_shaper_set_locked(struct rtl9617c_ni *ni,
				       unsigned int port_id,
				       bool enable, u64 rate_kbps,
				       u32 burst_bytes)
{
	u32 old_data0 = 0, old_data1 = 0;
	u32 data0, data1;
	int ret;

	if (port_id > 15)
		return -EINVAL;

	if (enable) {
		rtl_ni_rmw(ni, RTL_L2TE_SHP_IPG_CFG, 0x1fU,
			   TE_SHP_IPG_ETH_BYTES);
		rtl_ni_rmw(ni, RTL_L2TE_SHP_PORT_IPG_SEL,
			   0x3U << (port_id * 2), 0);
		regmap_update_bits(ni->regs, RTL_L2TE_GLB_CTRL,
				   RTL_L2TE_GLB_SHAPER_EN,
				   RTL_L2TE_GLB_SHAPER_EN);
		ret = l2te_port_shaper_read_locked(ni, port_id,
						   &old_data0, &old_data1);
		if (ret)
			return ret;
	} else {
		ret = l2te_wait_clear(ni, RTL_L2TE_SHP_PORT_ACCESS);
		if (ret)
			return ret;
	}

	te_shaper_pack_words(enable, rate_kbps, burst_bytes, old_data1,
			     &data0, &data1);

	rtl_ni_write(ni, RTL_L2TE_SHP_PORT_DATA0, data0);
	rtl_ni_write(ni, RTL_L2TE_SHP_PORT_DATA1, data1);
	rtl_ni_write(ni, RTL_L2TE_SHP_PORT_ACCESS,
		     L2TE_ACC_BUSY | L2TE_ACC_RBW_WRITE | (port_id & 0xfU));
	return l2te_wait_clear(ni, RTL_L2TE_SHP_PORT_ACCESS);
}

static int l3te_port_shaper_read_locked(struct rtl9617c_ni *ni,
					unsigned int dq_port,
					u32 *data0, u32 *data1)
{
	int ret;

	if (dq_port > 31)
		return -EINVAL;

	ret = l2te_wait_clear(ni, RTL_L3TE_SHP_PORT_ACCESS);
	if (ret)
		return ret;

	rtl_ni_write(ni, RTL_L3TE_SHP_PORT_ACCESS,
		     L2TE_ACC_BUSY | (dq_port & 0x1fU));
	ret = l2te_wait_clear(ni, RTL_L3TE_SHP_PORT_ACCESS);
	if (ret)
		return ret;

	*data0 = rtl_ni_read(ni, RTL_L3TE_SHP_PORT_DATA0);
	*data1 = rtl_ni_read(ni, RTL_L3TE_SHP_PORT_DATA1);
	return 0;
}

static int l3te_port_shaper_set_locked(struct rtl9617c_ni *ni,
				       unsigned int dq_port,
				       bool enable, u64 rate_kbps,
				       u32 burst_bytes)
{
	u32 old_data0 = 0, old_data1 = 0;
	u32 data0, data1;
	unsigned long flags;
	int ret;

	if (dq_port > 31)
		return -EINVAL;

	if (enable) {
		rtl_ni_rmw(ni, RTL_L3TE_SHP_IPG_CFG, 0x1fU,
			   TE_SHP_IPG_ETH_BYTES);
		if (dq_port < 16)
			rtl_ni_rmw(ni, RTL_L3TE_SHP_PORT_IPG_SEL,
				   0x3U << (dq_port * 2), 0);
		spin_lock_irqsave(&ni->te.lock, flags);
		regmap_update_bits(ni->regs, RTL_TE_GLB_CTRL,
				   RTL_TE_GLB_SHAPER_EN,
				   RTL_TE_GLB_SHAPER_EN);
		spin_unlock_irqrestore(&ni->te.lock, flags);

		ret = l3te_port_shaper_read_locked(ni, dq_port,
						   &old_data0, &old_data1);
		if (ret)
			return ret;
	} else {
		ret = l2te_wait_clear(ni, RTL_L3TE_SHP_PORT_ACCESS);
		if (ret)
			return ret;
	}

	te_shaper_pack_words(enable, rate_kbps, burst_bytes, old_data1,
			     &data0, &data1);

	rtl_ni_write(ni, RTL_L3TE_SHP_PORT_DATA0, data0);
	rtl_ni_write(ni, RTL_L3TE_SHP_PORT_DATA1, data1);
	rtl_ni_write(ni, RTL_L3TE_SHP_PORT_ACCESS,
		     L2TE_ACC_BUSY | L2TE_ACC_RBW_WRITE | (dq_port & 0x1fU));
	return l2te_wait_clear(ni, RTL_L3TE_SHP_PORT_ACCESS);
}

static void te_policer_pack_words(u64 cir_kbps, u64 pir_kbps, u32 burst_bytes,
				  u32 *data0, u32 *data1, u32 *data2)
{
	u32 cir_m, cir_k, pir_m, pir_k, min_bs, cbs, pbs;

	cir_kbps = clamp_t(u64, cir_kbps, 1ULL, 65535999ULL);
	pir_kbps = clamp_t(u64, max(pir_kbps, cir_kbps), 1ULL, 65535999ULL);
	cir_m = div_u64(cir_kbps, 1000ULL);
	cir_k = (u32)(cir_kbps - (u64)cir_m * 1000ULL);
	pir_m = div_u64(pir_kbps, 1000ULL);
	pir_k = (u32)(pir_kbps - (u64)pir_m * 1000ULL);
	min_bs = max_t(u32, 1U, (max(cir_m, pir_m) + 511U) >> 9);
	cbs = clamp_t(u32, DIV_ROUND_UP(burst_bytes ?: 65536U, 256U),
		      min_bs, 0xfffU);
	pbs = cbs;

	*data0 = (cir_k & 0x3ffU) | ((cir_m & 0xffffU) << 10) |
		 ((cbs & 0x3fU) << 26);
	*data1 = ((cbs >> 6) & 0x3fU) | ((pir_k & 0x3ffU) << 6) |
		 ((pir_m & 0xffffU) << 16);
	*data2 = pbs & 0xfffU;
}

static int l2te_port_policer_read_locked(struct rtl9617c_ni *ni,
					 unsigned int port_id,
					 u32 *data0, u32 *data1, u32 *data2)
{
	int ret;

	ASSERT_RTNL();

	if (port_id > 15)
		return -EINVAL;

	ret = l2te_wait_clear(ni, RTL_L2TE_POL_PORT_ACCESS);
	if (ret)
		return ret;

	rtl_ni_write(ni, RTL_L2TE_POL_PORT_ACCESS,
		     L2TE_ACC_BUSY | (port_id & 0xfU));
	ret = l2te_wait_clear(ni, RTL_L2TE_POL_PORT_ACCESS);
	if (ret)
		return ret;

	*data0 = rtl_ni_read(ni, RTL_L2TE_POL_PORT_DATA0);
	*data1 = rtl_ni_read(ni, RTL_L2TE_POL_PORT_DATA1);
	*data2 = rtl_ni_read(ni, RTL_L2TE_POL_PORT_DATA2);
	return 0;
}

static int l2te_port_policer_set_locked(struct rtl9617c_ni *ni,
					unsigned int port_id, bool enable,
					u64 cir_kbps, u64 pir_kbps,
					u32 burst_bytes)
{
	u32 data0, data1, data2, type;
	int ret;

	ASSERT_RTNL();

	if (port_id > 15)
		return -EINVAL;

	ret = l2te_wait_clear(ni, RTL_L2TE_POL_PORT_ACCESS);
	if (ret)
		return ret;

	if (enable) {
		ret = regmap_update_bits(ni->regs, RTL_L2TE_GLB_CTRL,
					 RTL_L2TE_GLB_POLICER_EN,
					 RTL_L2TE_GLB_POLICER_EN);
		if (ret)
			return ret;
		te_policer_pack_words(cir_kbps, pir_kbps, burst_bytes,
				      &data0, &data1, &data2);
		rtl_ni_write(ni, RTL_L2TE_POL_PORT_DATA0, data0);
		rtl_ni_write(ni, RTL_L2TE_POL_PORT_DATA1, data1);
		rtl_ni_write(ni, RTL_L2TE_POL_PORT_DATA2, data2);
		wmb();
		rtl_ni_write(ni, RTL_L2TE_POL_PORT_ACCESS,
			     L2TE_ACC_BUSY | L2TE_ACC_RBW_WRITE |
			     (port_id & 0xfU));
		ret = l2te_wait_clear(ni, RTL_L2TE_POL_PORT_ACCESS);
		if (ret)
			return ret;
	}

	/* 1 = RFC2698 (trTCM dual-rate CIR+PIR), 2 = RFC2697 (srTCM single-rate) */
	type = !enable ? 0U : ((pir_kbps > cir_kbps) ? 1U : 2U);
	rtl_ni_rmw(ni, RTL_L2TE_POL_PORT_CTRL0(port_id),
		   POL_CTRL0_TYPE_MASK | POL_CTRL0_PPS_MODE |
		   POL_CTRL0_IPG_MASK | POL_CTRL0_UPDATE_MODE,
		   FIELD_PREP(POL_CTRL0_TYPE_MASK, type) |
		   FIELD_PREP(POL_CTRL0_IPG_MASK, 20));
	return 0;
}

static int l3te_port_policer_read_locked(struct rtl9617c_ni *ni,
					 unsigned int port_id,
					 u32 *data0, u32 *data1, u32 *data2)
{
	int ret;

	ASSERT_RTNL();

	if (port_id >= NI_POL_PORT_SLOTS)
		return -EINVAL;

	ret = l2te_wait_clear(ni, RTL_L3TE_POL_PORT_ACCESS);
	if (ret)
		return ret;

	rtl_ni_write(ni, RTL_L3TE_POL_PORT_ACCESS,
		     L2TE_ACC_BUSY | (port_id & 0x7U));
	ret = l2te_wait_clear(ni, RTL_L3TE_POL_PORT_ACCESS);
	if (ret)
		return ret;

	*data0 = rtl_ni_read(ni, RTL_L3TE_POL_PORT_DATA0);
	*data1 = rtl_ni_read(ni, RTL_L3TE_POL_PORT_DATA1);
	*data2 = rtl_ni_read(ni, RTL_L3TE_POL_PORT_DATA2);
	return 0;
}

/*
 * Program L3TE SrcPort policer (0x90cc..0x90f8, ports 0..7 = physical lspid).
 * Required whenever NI RX bypasses L2FE directly into L3FE (hardware FE
 * offload enabled), where L2TE_POL_PORT is skipped completely.
 */
static int l3te_port_policer_set_locked(struct rtl9617c_ni *ni,
					unsigned int port_id, bool enable,
					u64 cir_kbps, u64 pir_kbps,
					u32 burst_bytes)
{
	u32 data0, data1, data2, type;
	int ret;

	ASSERT_RTNL();

	if (port_id >= NI_POL_PORT_SLOTS)
		return -EINVAL;

	ret = l2te_wait_clear(ni, RTL_L3TE_POL_PORT_ACCESS);
	if (ret)
		return ret;

	if (enable) {
		ret = rtl_te_policer_ensure_ready(&ni->te);
		if (ret)
			return ret;
		te_policer_pack_words(cir_kbps, pir_kbps, burst_bytes,
				      &data0, &data1, &data2);
		rtl_ni_write(ni, RTL_L3TE_POL_PORT_DATA0, data0);
		rtl_ni_write(ni, RTL_L3TE_POL_PORT_DATA1, data1);
		rtl_ni_write(ni, RTL_L3TE_POL_PORT_DATA2, data2);
		wmb();
		rtl_ni_write(ni, RTL_L3TE_POL_PORT_ACCESS,
			     L2TE_ACC_BUSY | L2TE_ACC_RBW_WRITE |
			     (port_id & 0x7U));
		ret = l2te_wait_clear(ni, RTL_L3TE_POL_PORT_ACCESS);
		if (ret)
			return ret;
	}

	/* 1 = RFC2698 (trTCM dual-rate CIR+PIR), 2 = RFC2697 (srTCM single-rate) */
	type = !enable ? 0U : ((pir_kbps > cir_kbps) ? 1U : 2U);
	rtl_ni_rmw(ni, RTL_L3TE_POL_PORT_CTRL0(port_id),
		   POL_CTRL0_TYPE_MASK | POL_CTRL0_PPS_MODE |
		   POL_CTRL0_IPG_MASK | POL_CTRL0_UPDATE_MODE,
		   FIELD_PREP(POL_CTRL0_TYPE_MASK, type) |
		   FIELD_PREP(POL_CTRL0_IPG_MASK, 20));
	return 0;
}

#define NI_LAN_DQ_PORT(id)	(8 + (id))

static void l2tm_es_set_weights(struct rtl9617c_ni *ni, unsigned int port_id,
				const u8 weights[NI_VOQ_NUM])
{
	unsigned int idx = (port_id == 15) ? 14 : port_id;
	u32 w30 = 0, w74 = 0;
	unsigned int q;

	if (idx >= 15)
		return;

	for (q = 0; q < 4; q++) {
		w30 |= (u32)weights[q] << (q * 8);
		w74 |= (u32)weights[q + 4] << (q * 8);
	}

	rtl_ni_rmw(ni, RTL_L2TM_ES_SCH_CFG0(idx), 0xffU, 0xffU);
	rtl_ni_write(ni, RTL_L2TM_ES_VOQ3_0_W(idx), w30);
	rtl_ni_write(ni, RTL_L2TM_ES_VOQ7_4_W(idx), w74);

	/*
	 * Offloaded PON/Wi-Fi/LAN -> LAN flows traverse L3QM DeepQ port
	 * (8 + port_id); sync its L3TM ES weights so strict/WRR applies across
	 * DeepQ as well as L2TM ES.
	 */
	if (ni->qm.lan_dq_bufs &&
	    (rtl_ni_is_ge(port_id) || port_id == RTL_NI_PORT_P6)) {
		unsigned int dq_port = NI_LAN_DQ_PORT(port_id);

		rtl_ni_rmw(ni, RTL_QM_SCH_CFG(dq_port),
			   RTL_QM_SCH_VOQ_EN, RTL_QM_SCH_VOQ_EN);
		rtl_ni_write(ni, RTL_QM_VOQ3_0_WEIGHT_RATIO_CFG(dq_port), w30);
		rtl_ni_write(ni, RTL_QM_VOQ3_0_WEIGHT_RATIO_CFG(dq_port) + 4,
			     w74);
	}
}

static bool ni_port_uses_lan_dq(struct rtl9617c_ni *ni, unsigned int port_id)
{
	return ni->qm.lan_dq_bufs &&
	       (rtl_ni_is_ge(port_id) || port_id == RTL_NI_PORT_P6);
}

static int qos_setup_tbf(struct rtl9617c_ni_port *port,
			 struct tc_tbf_qopt_offload *tbf)
{
	struct rtl9617c_ni *ni = port->ni;
	u64 kbps;
	int ret = 0, ret_l3 = 0;

	if (!tbf || port->id >= NI_MAX_PORT_SLOTS || tbf->parent != TC_H_ROOT)
		return -EOPNOTSUPP;

	ASSERT_RTNL();
	switch (tbf->command) {
	case TC_TBF_REPLACE:
		kbps = max_t(u64,
			     div_u64(tbf->replace_params.rate.rate_bytes_ps * 8ULL,
				     1000ULL),
			     1ULL);
		ret = l2te_port_shaper_set_locked(ni, port->id, true, kbps,
						  tbf->replace_params.max_size);
		if (ret)
			break;
		if (ni_port_uses_lan_dq(ni, port->id)) {
			ret = l3te_port_shaper_set_locked(ni,
							  NI_LAN_DQ_PORT(port->id),
							  true, kbps,
							  tbf->replace_params.max_size);
			if (ret) {
				if (!qos_st.tbf_handle[port->id])
					l2te_port_shaper_set_locked(ni, port->id,
								    false, 0, 0);
				break;
			}
		}
		qos_st.tbf_handle[port->id] = tbf->handle;
		break;
	case TC_TBF_DESTROY:
		if (qos_st.tbf_handle[port->id] != tbf->handle)
			break;
		qos_st.tbf_handle[port->id] = 0;
		ret = l2te_port_shaper_set_locked(ni, port->id, false, 0, 0);
		if (ni_port_uses_lan_dq(ni, port->id))
			ret_l3 = l3te_port_shaper_set_locked(ni,
							     NI_LAN_DQ_PORT(port->id),
							     false, 0, 0);
		if (!ret)
			ret = ret_l3;
		break;
	default:
		ret = -EOPNOTSUPP;
		break;
	}
	return ret;
}

static int qos_setup_mqprio(struct rtl9617c_ni_port *port,
			    struct tc_mqprio_qopt_offload *mq)
{
	u8 weights[NI_VOQ_NUM] = { };

	if (mq->qopt.num_tc > NI_VOQ_NUM)
		return -EINVAL;

	/* Weight 0 = Strict Priority across all 8 hardware VoQs */
	ASSERT_RTNL();
	if (port->id < NI_MAX_PORT_SLOTS) {
		qos_st.ets_handle[port->id] = 0;
		qos_st.ets_parent[port->id] = 0;
	}
	l2tm_es_set_weights(port->ni, port->id, weights);
	return 0;
}

int rtl_ni_qos_ets_to_weights(const struct tc_ets_qopt_offload *ets,
			      u8 weights[NI_VOQ_NUM])
{
	unsigned int voq, bands, max_q = 0;

	memset(weights, 0, NI_VOQ_NUM);
	if (!ets)
		return -EINVAL;
	if (ets->command == TC_ETS_DESTROY)
		return 0;
	if (ets->command != TC_ETS_REPLACE)
		return -EOPNOTSUPP;

	bands = ets->replace_params.bands;
	if (!bands || bands > NI_VOQ_NUM)
		return -EOPNOTSUPP;

	for (voq = 0; voq < bands; voq++)
		max_q = max(max_q, ets->replace_params.quanta[voq]);

	for (voq = 0; voq < NI_VOQ_NUM; voq++) {
		unsigned int band = ets->replace_params.priomap[voq];
		u32 q;

		if (band >= bands)
			band = voq;
		if (band >= bands)
			continue;
		q = ets->replace_params.quanta[band];
		if (q && max_q)
			weights[voq] = clamp_t(u32,
					       div_u64((u64)q * 255ULL + max_q / 2,
						       max_q),
					       1U, 255U);
	}
	return 0;
}

static int qos_setup_ets(struct rtl9617c_ni_port *port,
			 struct tc_ets_qopt_offload *ets)
{
	u8 weights[NI_VOQ_NUM] = { };
	int ret = 0;

	if (!ets || port->id >= NI_MAX_PORT_SLOTS)
		return -EOPNOTSUPP;

	ASSERT_RTNL();
	switch (ets->command) {
	case TC_ETS_REPLACE: {
		u32 tbf_h = qos_st.tbf_handle[port->id];

		if (ets->parent != TC_H_ROOT &&
		    (!tbf_h || ets->parent != TC_H_MAKE(tbf_h, 1))) {
			ret = -EOPNOTSUPP;
			break;
		}
		ret = rtl_ni_qos_ets_to_weights(ets, weights);
		if (ret)
			break;
		l2tm_es_set_weights(port->ni, port->id, weights);
		qos_st.ets_handle[port->id] = ets->handle;
		qos_st.ets_parent[port->id] = ets->parent;
		break;
	}
	case TC_ETS_DESTROY:
		if (!qos_st.ets_handle[port->id] ||
		    ets->handle != qos_st.ets_handle[port->id] ||
		    ets->parent != qos_st.ets_parent[port->id])
			break;
		qos_st.ets_handle[port->id] = 0;
		qos_st.ets_parent[port->id] = 0;
		l2tm_es_set_weights(port->ni, port->id, weights);
		break;
	default:
		ret = -EOPNOTSUPP;
		break;
	}
	return ret;
}

static int qos_setup_flower_port(struct rtl9617c_ni *ni, unsigned int port_id,
				 struct net_device *dev,
				 struct flow_cls_offload *f)
{
	const u64 allowed = BIT_ULL(FLOW_DISSECTOR_KEY_CONTROL) |
			    BIT_ULL(FLOW_DISSECTOR_KEY_BASIC) |
			    BIT_ULL(FLOW_DISSECTOR_KEY_META);
	const u64 max_kbps = 0xffffULL * 1000ULL + 0x3ffULL;
	const struct flow_action_entry *act;
	struct flow_match_basic basic;
	struct flow_match_control control;
	struct flow_match_meta meta;
	struct flow_rule *rule;
	u64 rate, peak, cir_kbps, pir_kbps, burst_bytes;
	u64 keys;
	bool need_fe_sync = false;
	int ret = 0, ret_l3 = 0;

	if (!ni || !f || port_id >= NI_POL_PORT_SLOTS)
		return -EOPNOTSUPP;

	ASSERT_RTNL();
	if (f->command == FLOW_CLS_DESTROY) {
		if (qos_st.police_active[port_id] &&
		    qos_st.police_cookie[port_id] == f->cookie) {
			ret = l2te_port_policer_set_locked(ni, port_id, false,
							   0, 0, 0);
			if (port_id == RTL_NI_PORT_PON) {
				ret_l3 = l3te_port_policer_set_locked(ni,
								      port_id,
								      false,
								      0, 0, 0);
			} else {
				ret_l3 = rtl_te_port_pol3_set(&ni->te, port_id,
							      false, 0, 0, 0);
				need_fe_sync = true;
			}
			if (!ret)
				ret = ret_l3;
			if (!ret) {
				qos_st.police_active[port_id] = false;
				qos_st.police_cookie[port_id] = 0;
			}
			if (need_fe_sync)
				rtl_fe_port_pol3_sync(ni->fe);
			return ret;
		}
		return 0;
	}

	rule = f->rule;
	if (f->command != FLOW_CLS_REPLACE || !rule ||
	    rule->action.num_entries != 1)
		return -EOPNOTSUPP;

	keys = rule->match.dissector->used_keys & ~allowed;
	if (keys || !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_CONTROL) ||
	    !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_BASIC))
		return -EOPNOTSUPP;
	flow_rule_match_basic(rule, &basic);
	flow_rule_match_control(rule, &control);
	if (basic.mask->n_proto || basic.mask->ip_proto ||
	    control.mask->thoff || control.mask->addr_type ||
	    control.mask->flags)
		return -EOPNOTSUPP;
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_META)) {
		flow_rule_match_meta(rule, &meta);

		if (meta.mask->l2_miss || meta.mask->ingress_iftype ||
		    (meta.mask->ingress_ifindex &&
		     (!dev || meta.mask->ingress_ifindex != ~0U ||
		      meta.key->ingress_ifindex != dev->ifindex)))
			return -EOPNOTSUPP;
	}

	if (qos_st.police_active[port_id] &&
	    qos_st.police_cookie[port_id] != f->cookie)
		return -EBUSY;

	act = &rule->action.entries[0];
	if (act->id != FLOW_ACTION_POLICE || !act->police.rate_bytes_ps ||
	    act->police.rate_pkt_ps || act->police.burst_pkt ||
	    act->police.overhead || act->police.avrate ||
	    act->police.exceed.act_id != FLOW_ACTION_DROP ||
	    act->police.notexceed.act_id != FLOW_ACTION_ACCEPT)
		return -EOPNOTSUPP;

	rate = act->police.rate_bytes_ps;
	peak = act->police.peakrate_bytes_ps;
	cir_kbps = div_u64(rate, 125ULL);
	if (!cir_kbps)
		return -EOPNOTSUPP;
	pir_kbps = peak ? max(cir_kbps, div_u64(peak, 125ULL)) : cir_kbps;
	if (pir_kbps > max_kbps)
		return -EOPNOTSUPP;
	/* tcf_police_burst() already delivers act->police.burst in bytes. */
	burst_bytes = clamp_t(u64, act->police.burst ?: 4096ULL, 1ULL,
			      0xfffULL * 256ULL);

	ret = l2te_port_policer_set_locked(ni, port_id, true,
					   cir_kbps, pir_kbps,
					   (u32)burst_bytes);
	if (!ret) {
		if (port_id == RTL_NI_PORT_PON) {
			ret = l3te_port_policer_set_locked(ni, port_id,
							   true, cir_kbps,
							   pir_kbps,
							   (u32)burst_bytes);
		} else {
			ret = rtl_te_port_pol3_set(&ni->te, port_id,
						   true, cir_kbps, pir_kbps,
						   (u32)burst_bytes);
			if (!ret)
				need_fe_sync = true;
		}
		if (ret && !qos_st.police_active[port_id])
			l2te_port_policer_set_locked(ni, port_id,
						     false, 0, 0, 0);
	}
	if (!ret) {
		qos_st.police_cookie[port_id] = f->cookie;
		qos_st.police_active[port_id] = true;
	}
	if (need_fe_sync)
		rtl_fe_port_pol3_sync(ni->fe);
	return ret;
}

static int qos_setup_flower(struct rtl9617c_ni_port *port,
			    struct flow_cls_offload *f)
{
	if (!port)
		return -EOPNOTSUPP;
	return qos_setup_flower_port(port->ni, port->id, port->dev, f);
}

static LIST_HEAD(rtl_ni_qos_block_cb_list);

static int rtl_ni_qos_block_cb(enum tc_setup_type type, void *type_data,
			       void *cb_priv)
{
	struct rtl9617c_ni_port *port = cb_priv;
	struct flow_cls_offload *f = type_data;

	if (type != TC_SETUP_CLSFLOWER || !f || f->common.chain_index)
		return -EOPNOTSUPP;

	return qos_setup_flower(port, f);
}

static int rtl_ni_qos_pon_block_cb(enum tc_setup_type type, void *type_data,
				   void *cb_priv)
{
	struct rtl_ni_pon_pol_ctx *ctx = cb_priv;
	struct flow_cls_offload *f = type_data;

	if (type != TC_SETUP_CLSFLOWER || !ctx || !ctx->ni || !f ||
	    f->common.chain_index)
		return -EOPNOTSUPP;

	return qos_setup_flower_port(ctx->ni, RTL_NI_PORT_PON, NULL, f);
}

static int qos_setup_block(struct rtl9617c_ni_port *port,
			   struct flow_block_offload *f)
{
	if (!f || f->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS)
		return -EOPNOTSUPP;

	return flow_block_cb_setup_simple(f, &rtl_ni_qos_block_cb_list,
					  rtl_ni_qos_block_cb,
					  port, port, true);
}

int rtl_ni_qos_setup_pon_tc(struct rtl9617c_ni *ni, enum tc_setup_type type,
			    void *type_data)
{
	struct flow_block_offload *f;

	if (!ni)
		return -EOPNOTSUPP;

	ASSERT_RTNL();
	switch (type) {
	case TC_SETUP_CLSFLOWER:
		return qos_setup_flower_port(ni, RTL_NI_PORT_PON, NULL,
					     type_data);
	case TC_SETUP_BLOCK:
		f = type_data;
		if (!f || f->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS)
			return -EOPNOTSUPP;
		qos_st.pon_pol.ni = ni;
		return flow_block_cb_setup_simple(f, &rtl_ni_qos_block_cb_list,
						  rtl_ni_qos_pon_block_cb,
						  &qos_st.pon_pol,
						  &qos_st.pon_pol, true);
	default:
		return -EOPNOTSUPP;
	}
}

int rtl_ni_qos_setup_tc(struct rtl9617c_ni_port *port, enum tc_setup_type type,
			void *type_data)
{
	switch (type) {
	case TC_SETUP_QDISC_TBF:
		return qos_setup_tbf(port, type_data);
	case TC_SETUP_QDISC_MQPRIO:
		return qos_setup_mqprio(port, type_data);
	case TC_SETUP_QDISC_ETS:
		return qos_setup_ets(port, type_data);
	case TC_SETUP_CLSFLOWER:
		return qos_setup_flower(port, type_data);
	case TC_SETUP_BLOCK:
		return qos_setup_block(port, type_data);
	default:
		return -EOPNOTSUPP;
	}
}

#ifdef CONFIG_DEBUG_FS
static void te_shaper_unpack_words(u32 data0, u32 data1, u32 *state,
				   u64 *kbps, u32 *bs)
{
	u32 rate_k = data0 & 0x3ffU;
	u32 rate_m = (data0 >> 10) & 0xffffU;

	*state = FIELD_GET(TE_SHP_STATE_MASK, data1);
	*kbps = (u64)rate_m * 1000ULL + rate_k;
	*bs = ((data0 >> 26) & 0x3fU) | ((data1 & 0x3fU) << 6);
}

static int rtl_ni_qos_shaper_show(struct seq_file *m, void *unused)
{
	struct rtl9617c_ni *ni = m->private;
	u32 l2_glb, l3_glb, l2_ipg, l2_ipg_sel, l3_ipg, l3_ipg_sel;
	unsigned int i;

	rtnl_lock();
	l2_glb = rtl_ni_read(ni, RTL_L2TE_GLB_CTRL);
	l3_glb = rtl_ni_read(ni, RTL_TE_GLB_CTRL);
	l2_ipg = rtl_ni_read(ni, RTL_L2TE_SHP_IPG_CFG);
	l2_ipg_sel = rtl_ni_read(ni, RTL_L2TE_SHP_PORT_IPG_SEL);
	l3_ipg = rtl_ni_read(ni, RTL_L3TE_SHP_IPG_CFG);
	l3_ipg_sel = rtl_ni_read(ni, RTL_L3TE_SHP_PORT_IPG_SEL);

	seq_printf(m, "l2te_glb=0x%08x (shaper_en=%u) l3te_glb=0x%08x (shaper_en=%u)\n",
		   l2_glb, !!(l2_glb & RTL_L2TE_GLB_SHAPER_EN),
		   l3_glb, !!(l3_glb & RTL_TE_GLB_SHAPER_EN));
	seq_printf(m, "l2te_ipg=0x%08x sel=0x%08x l3te_ipg=0x%08x sel=0x%08x lan_dq_bufs=%u\n",
		   l2_ipg, l2_ipg_sel, l3_ipg, l3_ipg_sel, ni->qm.lan_dq_bufs);

	for (i = 0; i < NI_MAX_PORT_SLOTS; i++) {
		struct rtl9617c_ni_port *port = ni->ports[i];
		u32 l2_d0 = 0, l2_d1 = 0, l3_d0 = 0, l3_d1 = 0;
		u32 l2_st = 0, l2_bs = 0, l3_st = 0, l3_bs = 0;
		u64 l2_kbps = 0, l3_kbps = 0;
		u32 w30, w74, dq_w30 = 0, dq_w74 = 0;

		if (!port)
			continue;

		if (!l2te_port_shaper_read_locked(ni, i, &l2_d0, &l2_d1))
			te_shaper_unpack_words(l2_d0, l2_d1, &l2_st, &l2_kbps,
					       &l2_bs);
		w30 = rtl_ni_read(ni, RTL_L2TM_ES_VOQ3_0_W(i));
		w74 = rtl_ni_read(ni, RTL_L2TM_ES_VOQ7_4_W(i));

		seq_printf(m,
			   "port[%u] dev=%s tbf=0x%08x ets=0x%08x(parent=0x%08x) l2te(st=%u rate=%llukbps bs=%u) l2tm_w=%08x/%08x",
			   i, port->dev ? port->dev->name : "-",
			   qos_st.tbf_handle[i], qos_st.ets_handle[i],
			   qos_st.ets_parent[i], l2_st, l2_kbps, l2_bs,
			   w30, w74);

		if (ni_port_uses_lan_dq(ni, i)) {
			unsigned int dq = NI_LAN_DQ_PORT(i);

			if (!l3te_port_shaper_read_locked(ni, dq, &l3_d0, &l3_d1))
				te_shaper_unpack_words(l3_d0, l3_d1, &l3_st,
						       &l3_kbps, &l3_bs);
			dq_w30 = rtl_ni_read(ni,
					     RTL_QM_VOQ3_0_WEIGHT_RATIO_CFG(dq));
			dq_w74 = rtl_ni_read(ni,
					     RTL_QM_VOQ3_0_WEIGHT_RATIO_CFG(dq) + 4);
			seq_printf(m,
				   " l3te_dq[%u](st=%u rate=%llukbps bs=%u) dq_w=%08x/%08x",
				   dq, l3_st, l3_kbps, l3_bs, dq_w30, dq_w74);
		}
		seq_putc(m, '\n');
	}
	rtnl_unlock();
	return 0;
}

static int rtl_ni_qos_shaper_open(struct inode *inode, struct file *file)
{
	return single_open(file, rtl_ni_qos_shaper_show, inode->i_private);
}

static const struct file_operations rtl_ni_qos_shaper_fops = {
	.owner = THIS_MODULE,
	.open = rtl_ni_qos_shaper_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static void te_policer_unpack_words(u32 data0, u32 data1, u32 data2,
				    u64 *cir_kbps, u64 *pir_kbps,
				    u32 *cbs, u32 *pbs)
{
	u32 cir_k = data0 & 0x3ffU;
	u32 cir_m = (data0 >> 10) & 0xffffU;
	u32 pir_k = (data1 >> 6) & 0x3ffU;
	u32 pir_m = (data1 >> 16) & 0xffffU;

	*cir_kbps = (u64)cir_m * 1000ULL + cir_k;
	*pir_kbps = (u64)pir_m * 1000ULL + pir_k;
	*cbs = ((data0 >> 26) & 0x3fU) | ((data1 & 0x3fU) << 6);
	*pbs = data2 & 0xfffU;
}

static void rtl_ni_qos_policer_show_port(struct seq_file *m,
					 struct rtl9617c_ni *ni,
					 unsigned int id, const char *dev_name)
{
	u32 l2_ctrl, l3_ctrl, l2_type, l3_type = 0;
	u32 l2_d0 = 0, l2_d1 = 0, l2_d2 = 0, l3_d0 = 0, l3_d1 = 0, l3_d2 = 0;
	u64 l2_cir = 0, l2_pir = 0, l3_cir = 0, l3_pir = 0;
	u32 l2_cbs = 0, l2_pbs = 0, l3_cbs = 0, l3_pbs = 0;
	u8 pol3_slot = 0;

	l2_ctrl = rtl_ni_read(ni, RTL_L2TE_POL_PORT_CTRL0(id));
	l2_type = FIELD_GET(POL_CTRL0_TYPE_MASK, l2_ctrl);
	if (l2_type &&
	    !l2te_port_policer_read_locked(ni, id, &l2_d0, &l2_d1, &l2_d2))
		te_policer_unpack_words(l2_d0, l2_d1, l2_d2,
					&l2_cir, &l2_pir, &l2_cbs, &l2_pbs);

	if (id == RTL_NI_PORT_PON) {
		l3_ctrl = rtl_ni_read(ni, RTL_L3TE_POL_PORT_CTRL0(id));
		l3_type = FIELD_GET(POL_CTRL0_TYPE_MASK, l3_ctrl);
		if (l3_type &&
		    !l3te_port_policer_read_locked(ni, id,
						   &l3_d0, &l3_d1, &l3_d2))
			te_policer_unpack_words(l3_d0, l3_d1, l3_d2,
						&l3_cir, &l3_pir,
						&l3_cbs, &l3_pbs);
	} else {
		rtl_te_port_pol3_read(&ni->te, id, &l3_type, &l3_cir, &l3_pir,
				      &l3_cbs, &l3_pbs, &pol3_slot);
	}

	seq_printf(m,
		   "port[%u] dev=%s active=%u l2te(type=%u cir=%llukbps pir=%llukbps cbs=%u) l3te(type=%u cir=%llukbps pir=%llukbps cbs=%u)",
		   id, dev_name, qos_st.police_active[id] ? 1U : 0U,
		   l2_type, l2_cir, l2_pir, l2_cbs,
		   l3_type, l3_cir, l3_pir, l3_cbs);
	if (id != RTL_NI_PORT_PON && pol3_slot)
		seq_printf(m, " pol3_slot=%u", pol3_slot);
	seq_putc(m, '\n');
}

static int rtl_ni_qos_policer_show(struct seq_file *m, void *unused)
{
	struct rtl9617c_ni *ni = m->private;
	u32 l2_glb, l3_glb, pol_cfg, fe_pol_cfg, pol3_cfg;
	unsigned int i;

	rtnl_lock();
	l2_glb = rtl_ni_read(ni, RTL_L2TE_GLB_CTRL);
	l3_glb = rtl_ni_read(ni, RTL_TE_GLB_CTRL);
	pol_cfg = rtl_ni_read(ni, L3TE_POL_GLB_CFG);
	fe_pol_cfg = rtl_ni_read(ni, L3TE_FE_POL_GLB_CFG);
	pol3_cfg = rtl_ni_read(ni, L3TE_POL_FLOW3_CFG(0));

	seq_printf(m,
		   "l2te_glb=0x%08x (pol_en=%u) l3te_glb=0x%08x (pol_en=%u) pol_cfg_9180=0x%08x fe_pol_cfg_30ac=0x%08x pol3_cfg_9184=0x%08x\n",
		   l2_glb, !!(l2_glb & RTL_L2TE_GLB_POLICER_EN),
		   l3_glb, !!(l3_glb & RTL_TE_GLB_POLICER_EN),
		   pol_cfg, fe_pol_cfg, pol3_cfg);

	for (i = 0; i < NI_MAX_PORT_SLOTS; i++) {
		struct rtl9617c_ni_port *port = ni->ports[i];

		if (!port)
			continue;
		rtl_ni_qos_policer_show_port(m, ni, i,
					     port->dev ? port->dev->name : "-");
	}

	rtl_ni_qos_policer_show_port(m, ni, RTL_NI_PORT_PON, "pon0");

	rtnl_unlock();
	return 0;
}

static int rtl_ni_qos_policer_open(struct inode *inode, struct file *file)
{
	return single_open(file, rtl_ni_qos_policer_show, inode->i_private);
}

static const struct file_operations rtl_ni_qos_policer_fops = {
	.owner = THIS_MODULE,
	.open = rtl_ni_qos_policer_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

void rtl_ni_qos_debugfs_init(struct rtl9617c_ni *ni, struct dentry *dir)
{
	if (!ni || IS_ERR_OR_NULL(dir))
		return;
	debugfs_create_file("shaper", 0400, dir, ni, &rtl_ni_qos_shaper_fops);
	debugfs_create_file("port_policer", 0400, dir, ni,
			    &rtl_ni_qos_policer_fops);
}
#else
void rtl_ni_qos_debugfs_init(struct rtl9617c_ni *ni, struct dentry *dir)
{
}
#endif
