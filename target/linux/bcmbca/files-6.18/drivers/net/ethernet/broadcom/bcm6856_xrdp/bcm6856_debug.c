// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Broadcom BCM6856 XRDP debugfs (/sys/kernel/debug/xrdp/) and sysfs
 * (/sys/kernel/bcm6856_xrdp/) hardware introspection interfaces.
 */

#include <linux/bcm6856_xrdp_offload.h>
#include <linux/debugfs.h>
#include <linux/io.h>
#include <linux/kobject.h>
#include <linux/phy.h>
#include <linux/seq_file.h>
#include <linux/sysfs.h>
#include <linux/uaccess.h>

#include "bcm6856_xrdp.h"

/* ------------------------------------------------------------------
 * /sys/kernel/debug/xrdp/
 * ------------------------------------------------------------------ */

static int bcm6856_sbpm_status_show(struct seq_file *s, void *unused)
{
	struct bcm6856_xrdp_priv *priv = s->private;
	void __iomem *sbpm = bcm6856_sbpm_regs(priv);
	struct bcm6856_sbpm_stats st;

	spin_lock_bh(&priv->hw_lock);
	st = priv->sbpm_stats;
	spin_unlock_bh(&priv->hw_lock);

	seq_printf(s, "GL_BAC:        0x%08x\n",
		   readl_relaxed(sbpm + BCM6856_SBPM_GL_BAC));
	seq_printf(s, "ALLOC_RPLY:    0x%08x\n",
		   readl_relaxed(sbpm + BCM6856_SBPM_ALLOC_STAT));
	seq_printf(s, "LINK_RPLY:     0x%08x\n",
		   readl_relaxed(sbpm + BCM6856_SBPM_LINK_STAT));
	seq_printf(s, "NEXT_RPLY:     0x%08x\n",
		   readl_relaxed(sbpm + BCM6856_SBPM_NEXT_STAT));
	seq_printf(s, "FREE_RPLY:     0x%08x\n",
		   readl_relaxed(sbpm + BCM6856_SBPM_FREE_STAT));
	seq_printf(s, "ISR:           0x%08x\n",
		   readl_relaxed(sbpm + BCM6856_SBPM_ISR));
	seq_printf(s, "alloc_ok:      %llu\n", st.alloc_ok);
	seq_printf(s, "alloc_fail:    %llu\n", st.alloc_fail);
	seq_printf(s, "link_fail:     %llu\n", st.link_fail);
	seq_printf(s, "free_ok:       %llu\n", st.free_ok);
	seq_printf(s, "free_nack:     %llu\n", st.free_nack);
	seq_printf(s, "free_timeout:  %llu\n", st.free_timeout);
	seq_printf(s, "next_timeout:  %llu\n", st.next_timeout);
	seq_printf(s, "copy_err:      %llu\n", st.copy_err);
	seq_printf(s, "rx_flush_free: %llu\n", st.rx_flush_freed);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(bcm6856_sbpm_status);

static int bcm6856_ports_status_show(struct seq_file *s, void *unused)
{
	struct bcm6856_xrdp_priv *priv = s->private;
	static const u32 port_order[] = { 6, 5, 2, 1, 0 };
	u64 hits[64];
	int i;

	spin_lock_bh(&priv->hw_lock);
	memcpy(hits, priv->src_port_hits, sizeof(hits));
	spin_unlock_bh(&priv->hw_lock);
	for (i = 0; i < 64; i++)
		hits[i] += READ_ONCE(priv->src_port_hits_q1[i]);

	for (i = 0; i < ARRAY_SIZE(port_order); i++) {
		u32 p = port_order[i];
		struct bcm6856_port *port = priv->ports[p];
		unsigned int start;
		u64 rx_p = 0, rx_b = 0, rx_d = 0, rx_e = 0;
		u64 tx_p = 0, tx_b = 0, tx_d = 0, tx_e = 0;

		if (!port)
			continue;

		do {
			start = u64_stats_fetch_begin(&port->rx_stats.syncp);
			rx_p = u64_stats_read(&port->rx_stats.rx_packets);
			rx_b = u64_stats_read(&port->rx_stats.rx_bytes);
			rx_d = u64_stats_read(&port->rx_stats.rx_dropped);
			rx_e = u64_stats_read(&port->rx_stats.rx_errors);
		} while (u64_stats_fetch_retry(&port->rx_stats.syncp, start));
		do {
			start = u64_stats_fetch_begin(&port->tx_stats.syncp);
			tx_p = u64_stats_read(&port->tx_stats.tx_packets);
			tx_b = u64_stats_read(&port->tx_stats.tx_bytes);
			tx_d = u64_stats_read(&port->tx_stats.tx_dropped);
			tx_e = u64_stats_read(&port->tx_stats.tx_errors);
		} while (u64_stats_fetch_retry(&port->tx_stats.syncp, start));
		{
			u64 q1_p, q1_b, q1_d, q1_e;

			do {
				start = u64_stats_fetch_begin(&port->rx_q1_stats.syncp);
				q1_p = u64_stats_read(&port->rx_q1_stats.rx_packets);
				q1_b = u64_stats_read(&port->rx_q1_stats.rx_bytes);
				q1_d = u64_stats_read(&port->rx_q1_stats.rx_dropped);
				q1_e = u64_stats_read(&port->rx_q1_stats.rx_errors);
			} while (u64_stats_fetch_retry(&port->rx_q1_stats.syncp, start));
			rx_p += q1_p;
			rx_b += q1_b;
			rx_d += q1_d;
			rx_e += q1_e;
		}

		seq_printf(s, "[port %u / %s] open=%d link=%d speed=%d duplex=%d flags=0x%x\n",
			   p, port->ndev->name, port->opened, port->link,
			   port->speed, port->duplex, port->ndev->flags);
		if (port->is_pon) {
			void __iomem *rxw = bcm6856_bbh_rx_wan_regs(priv);
			void __iomem *txw = bcm6856_bbh_tx_wan_regs(priv);
			u8 tc = READ_ONCE(priv->pon_def_tcont);
			u8 hw_seq = readb_relaxed(priv->bbh + BCM6856_BBH_WAN_TX_SEQ + tc);
			u8 sw_cnt = readb_relaxed(priv->bbh + BCM6856_BBH_WAN_HOST_TX_CNT + tc);
			u8 fp_cnt = readb_relaxed(priv->bbh + BCM6856_BBH_WAN_FP_TX_CNT + tc);

			seq_printf(s, "  PON cfg=%d mode=%u tx_en=%d def_flow=%u def_tcont=%u omci_flow=%u\n",
				   priv->pon_configured ? 1 : 0, priv->pon_mode,
				   priv->pon_tx_en ? 1 : 0, priv->pon_def_flow,
				   tc, priv->pon_omci_flow);
			seq_printf(s, "  wan_seq[tcont %u] sw=%u fp=%u hw=%u out=%u\n",
				   tc, sw_cnt, fp_cnt, hw_seq,
				   (u8)((sw_cnt + fp_cnt) - hw_seq));
			seq_printf(s, "  SW RX pkts=%llu bytes=%llu drop=%llu err=%llu (ploam=%llu omci=%llu oam=%llu)\n",
				   rx_p, rx_b, rx_d, rx_e,
				   priv->pon_rx_ploam, priv->pon_rx_omci, priv->pon_rx_oam);
			seq_printf(s, "  SW TX pkts=%llu bytes=%llu drop=%llu err=%llu (raw=%llu raw_drop=%llu)\n",
				   tx_p, tx_b, tx_d, tx_e,
				   priv->pon_tx_raw_pkts, priv->pon_tx_raw_drops);
			seq_printf(s, "  BBH_WAN RX inpkt=%u ploam=%u crc=%u TX ddrpkt=%u srampkt=%u pddrop=%u\n",
				   readl_relaxed(rxw + BCM6856_BBH_RX_PM_INPKT),
				   readl_relaxed(rxw + BCM6856_BBH_RX_PM_INPLOAM),
				   readl_relaxed(rxw + BCM6856_BBH_RX_PM_CRCERROR),
				   readl_relaxed(txw + BCM6856_BBH_TX_DBG_DDRPKT),
				   readl_relaxed(txw + BCM6856_BBH_TX_DBG_SRAMPKT),
				   readl_relaxed(txw + BCM6856_BBH_TX_DBG_PDDROP));
		} else {
			void __iomem *conf = bcm6856_umac_conf(priv, p);
			void __iomem *mib = bcm6856_umac_mib(priv, p);
			void __iomem *top = bcm6856_umac_top(priv, p);
			u8 hw_seq = readb_relaxed(priv->bbh + BCM6856_BBH_TX_SEQ + p);
			u8 sw_cnt = readb_relaxed(priv->bbh + BCM6856_BBH_HOST_TX_CNT + p);
			u8 fp_cnt = readb_relaxed(priv->bbh + BCM6856_BBH_FP_TX_CNT + p);

			seq_printf(s, "  UMAC CMD=0x%08x IPG=0x%08x RX_MAX=0x%08x TOP=0x%08x\n",
				   readl_relaxed(conf + BCM6856_UMAC_CMD),
				   readl_relaxed(conf + BCM6856_UMAC_HD_BKP_CNTL),
				   readl_relaxed(conf + BCM6856_UMAC_RX_MAX_PKT_SIZE),
				   readl_relaxed(top + BCM6856_UMAC_TOP_CTRL));
			seq_printf(s, "  tx_seq sw=%u fp=%u hw=%u out=%u\n",
				   sw_cnt, fp_cnt, hw_seq,
				   (u8)((sw_cnt + fp_cnt) - hw_seq));
			seq_printf(s, "  SW RX pkts=%llu bytes=%llu drop=%llu err=%llu\n",
				   rx_p, rx_b, rx_d, rx_e);
			seq_printf(s, "  SW TX pkts=%llu bytes=%llu drop=%llu err=%llu\n",
				   tx_p, tx_b, tx_d, tx_e);
			seq_printf(s, "  MIB RX pkt=%u bytes=%u fcs=%u ovr=%u TX pkt=%u bytes=%u fcs=%u\n",
				   readl_relaxed(mib + BCM6856_MIB_RX_PKT),
				   readl_relaxed(mib + BCM6856_MIB_RX_BYTES),
				   readl_relaxed(mib + BCM6856_MIB_RX_FCS),
				   readl_relaxed(mib + BCM6856_MIB_RX_OVR),
				   readl_relaxed(mib + BCM6856_MIB_TX_PKTS),
				   readl_relaxed(mib + BCM6856_MIB_TX_BYTES),
				   readl_relaxed(mib + BCM6856_MIB_TX_FCS));
		}
	}

	seq_puts(s, "\nRX raw src_port ((w2 >> 25) & 0x3f) histogram:\n");
	for (i = 0; i < 64; i++) {
		if (hits[i])
			seq_printf(s, "  src[%d] (mod32=%d): %llu\n",
				   i, i & 0x1f, hits[i]);
	}

	seq_printf(s, "\nrx_idx=%u use_rx_irq=%d irq=%d irq_cnt=%llu irq1=%d irq1_cnt=%llu rx_c3_pkts=%llu rx_c7_pkts=%llu poll_interval_ns=%llu open_mask=0x%x\n",
		   priv->rx_idx, priv->use_rx_irq ? 1 : 0, priv->rx_irq,
		   priv->rx_irq_count, priv->rx_irq1, priv->rx_irq1_count,
		   priv->rx_c3_pkts, priv->rx_c7_pkts, priv->poll_interval_ns,
		   priv->open_ports_mask);
	seq_printf(s, "tx_ring_active=%d tx_prod=%u tx_cons=0x%04x fpm_tx_ready=%d fpm_phys=%pa fpm_pkts=%llu fpm_fail=%llu sbpm_pkts=%llu bbh_ddrbyte=%u\n",
		   priv->tx_ring_active ? 1 : 0, priv->tx_ring_prod & 63U,
		   bcm6856_be32_read(priv->bbh + BCM6856_BBH_TX_RING_CONS),
		   priv->fpm_tx_ready ? 1 : 0, &priv->fpm_phys,
		   priv->fpm_tx_pkts, priv->fpm_tx_alloc_fail,
		   priv->sbpm_tx_pkts,
		   readl_relaxed(priv->xrdp + BCM6856_XRDP_BBH_TX_LAN +
				 BCM6856_BBH_TX_DBG_DDRBYTE));
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(bcm6856_ports_status);

static int yt8821_dbg_read_ext(struct bcm6856_mdio5 *mdio, u16 reg)
{
	int ret;

	ret = bcm6856_mdio5_write_c22(mdio, BCM6856_YT8821_MDIO_ADDR,
				      0x1e, reg);
	if (ret)
		return ret;
	return bcm6856_mdio5_read_c22(mdio, BCM6856_YT8821_MDIO_ADDR, 0x1f);
}

static int bcm6856_serdes_yt8821_show(struct seq_file *s, void *unused)
{
	static const int xgxs_speeds[] = { 10, 100, 1000, 2500 };
	struct bcm6856_xrdp_priv *priv = s->private;
	void __iomem *sgmii = bcm6856_sgmii_regs(priv);
	struct mii_bus *ext_bus = priv->mdio.ext_mii_bus ?
				  priv->mdio.ext_mii_bus : priv->mdio.mii_bus;
	int xgxs;

	/* Serialize YT8821 0x1e/0x1f ext register pairs with phylib. */
	if (ext_bus)
		mutex_lock(&ext_bus->mdio_lock);

	xgxs = bcm6856_sgmii_read(priv, 0x8122U);

	seq_puts(s, "=== BCM6856 SGMIIPLUS2 (MDIO 6) ===\n");
	seq_printf(s, "SGMII_CTRL (0x82db2284): 0x%08x\n",
		   readl_relaxed(sgmii + BCM6856_SGMII_CTRL));
	seq_printf(s, "SGMII_STAT (0x82db2288): 0x%08x\n",
		   readl_relaxed(sgmii + BCM6856_SGMII_STAT));
	seq_printf(s, "last_speed=%u pll_locked=%d tuning_complete=%d\n",
		   priv->last_sgmii_speed, priv->sgmii_pll_locked ? 1 : 0,
		   priv->sgmii_tuning_complete ? 1 : 0);
	seq_printf(s, "BLK0 BMCR (0x0000):      0x%04x\n",
		   bcm6856_sgmii_read(priv, 0x0000U) & 0xffff);
	if (xgxs >= 0)
		seq_printf(s, "XGXS_STATUS1 (0x8122):   0x%04x (link=%d speed=%d Mbps)\n",
			   xgxs & 0xffff, !!(xgxs & BIT(8)),
			   xgxs_speeds[xgxs & 0x3]);
	else
		seq_printf(s, "XGXS_STATUS1 (0x8122):   err %d\n", xgxs);
	seq_printf(s, "PLL (0x8000:0x10):       0x%04x\n",
		   bcm6856_sgmii_read(priv, 0x8000U) & 0xffff);
	seq_printf(s, "DIG (0x8300:0x10):       0x%04x\n",
		   bcm6856_sgmii_read(priv, 0x8300U) & 0xffff);
	seq_printf(s, "DIG (0x8300:0x18):       0x%04x\n",
		   bcm6856_sgmii_read(priv, 0x8308U) & 0xffff);
	seq_printf(s, "MISC (0x8340:0x1a):      0x%04x\n",
		   bcm6856_sgmii_read(priv, 0x834aU) & 0xffff);
	seq_printf(s, "1G (0x8470:0x13):        0x%04x\n",
		   bcm6856_sgmii_read(priv, 0x8473U) & 0xffff);

	{
		int id1 = bcm6856_mdio5_read_c22(&priv->mdio,
						 BCM6856_EXT_PHY_MDIO_ADDR, 0x02);
		int id2 = bcm6856_mdio5_read_c22(&priv->mdio,
						 BCM6856_EXT_PHY_MDIO_ADDR, 0x03);
		int c45_id1 = bcm6856_mdio5_read_c45(&priv->mdio,
						     BCM6856_EXT_PHY_MDIO_ADDR,
						     MDIO_MMD_PMAPMD, 0x02);
		int c45_id2 = bcm6856_mdio5_read_c45(&priv->mdio,
						     BCM6856_EXT_PHY_MDIO_ADDR,
						     MDIO_MMD_PMAPMD, 0x03);

		if (id1 == 0x4f51) {
			seq_puts(s, "\n=== Motorcomm YT8821C (ext MDIO 7, C22) ===\n");
			seq_printf(s, "BMCR (0x00):     0x%04x\n",
				   bcm6856_mdio5_read_c22(&priv->mdio,
							  BCM6856_EXT_PHY_MDIO_ADDR, 0x00) & 0xffff);
			seq_printf(s, "BMSR (0x01):     0x%04x\n",
				   bcm6856_mdio5_read_c22(&priv->mdio,
							  BCM6856_EXT_PHY_MDIO_ADDR, 0x01) & 0xffff);
			seq_printf(s, "PHYSID1 (0x02):  0x%04x\n", id1 & 0xffff);
			seq_printf(s, "PHYSID2 (0x03):  0x%04x\n", id2 & 0xffff);
			seq_printf(s, "PHYSR (0x11):    0x%04x\n",
				   bcm6856_mdio5_read_c22(&priv->mdio,
							  BCM6856_EXT_PHY_MDIO_ADDR, 0x11) & 0xffff);
			seq_printf(s, "EXT 0xa000:      0x%04x\n",
				   yt8821_dbg_read_ext(&priv->mdio, 0xa000U) & 0xffff);
			seq_printf(s, "EXT 0xa001:      0x%04x\n",
				   yt8821_dbg_read_ext(&priv->mdio, 0xa001U) & 0xffff);
			seq_printf(s, "EXT 0x0027:      0x%04x\n",
				   yt8821_dbg_read_ext(&priv->mdio, 0x0027U) & 0xffff);
		} else if (c45_id1 == 0x001c || id1 == 0x001c) {
			seq_puts(s, "\n=== Realtek RTL8221B (ext MDIO 7, C45) ===\n");
			seq_printf(s, "PMA ID1/ID2:     0x%04x:0x%04x (C22 0x%04x:0x%04x)\n",
				   c45_id1 & 0xffff, c45_id2 & 0xffff,
				   id1 & 0xffff, id2 & 0xffff);
			seq_printf(s, "PMA CTRL1/STAT1: 0x%04x / 0x%04x\n",
				   bcm6856_mdio5_read_c45(&priv->mdio,
							  BCM6856_EXT_PHY_MDIO_ADDR,
							  MDIO_MMD_PMAPMD, 0x0000) & 0xffff,
				   bcm6856_mdio5_read_c45(&priv->mdio,
							  BCM6856_EXT_PHY_MDIO_ADDR,
							  MDIO_MMD_PMAPMD, 0x0001) & 0xffff);
			seq_printf(s, "VND1 0x697a/7580:0x%04x / 0x%04x\n",
				   bcm6856_mdio5_read_c45(&priv->mdio,
							  BCM6856_EXT_PHY_MDIO_ADDR,
							  MDIO_MMD_VEND1, 0x697a) & 0xffff,
				   bcm6856_mdio5_read_c45(&priv->mdio,
							  BCM6856_EXT_PHY_MDIO_ADDR,
							  MDIO_MMD_VEND1, 0x7580) & 0xffff);
			seq_printf(s, "VND2 PHYSR a434: 0x%04x\n",
				   bcm6856_mdio5_read_c45(&priv->mdio,
							  BCM6856_EXT_PHY_MDIO_ADDR,
							  MDIO_MMD_VEND2, 0xa434) & 0xffff);
		} else {
			seq_printf(s, "\n=== External 2.5G PHY (MDIO 7): C22=%04x:%04x C45=%04x:%04x ===\n",
				   id1 & 0xffff, id2 & 0xffff,
				   c45_id1 & 0xffff, c45_id2 & 0xffff);
		}
	}

	if (ext_bus)
		mutex_unlock(&ext_bus->mdio_lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(bcm6856_serdes_yt8821);

static void bcm6856_dump_block(struct seq_file *s, const char *name,
			       phys_addr_t phys, void __iomem *base)
{
	if (!base) {
		seq_printf(s, "%s (%pa): not mapped\n", name, &phys);
		return;
	}
	seq_printf(s, "%s (%pa): %08x %08x %08x %08x\n", name, &phys,
		   readl_relaxed(base + 0x00), readl_relaxed(base + 0x04),
		   readl_relaxed(base + 0x08), readl_relaxed(base + 0x0c));
}

static int bcm6856_runner_status_show(struct seq_file *s, void *unused)
{
	struct bcm6856_xrdp_priv *priv = s->private;
	void __iomem *rnr = priv->xrdp + BCM6856_XRDP_RNR_REGS;
	void __iomem *bbh_rx5 = priv->xrdp + BCM6856_XRDP_BBH_RX5;
	char fw_src[sizeof(priv->fw_source)];
	size_t fw_sz;
	bool attached, loaded;
	u32 offload_en;
	int c;

	spin_lock_bh(&priv->hw_lock);
	strscpy(fw_src, priv->fw_source, sizeof(fw_src));
	fw_sz = priv->fw_size;
	attached = priv->attached_running;
	loaded = priv->fw_loaded;
	offload_en = priv->rnr_offload_enabled;
	spin_unlock_bh(&priv->hw_lock);

	seq_printf(s, "attached_running=%d fw_loaded=%d fw_source=%s fw_size=%zu rnr_offload_enabled=%u\n",
		   attached ? 1 : 0, loaded ? 1 : 0,
		   fw_src[0] ? fw_src : "none",
		   fw_sz, offload_en);
	seq_printf(s, "fastpath: enable=%u init_done=%u policy=0x%x hits=%u v6_hits=%u freed=%u miss=%u v6_miss=%u nonip=%u fakeip=%u quic_drop=%u vlan=%u pppoe=%u txfull=%u tcam_hits=%u tcam_drop=%u tcam_bypass=%u tcam_direct=%u tcam_qos=%u\n",
		   bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_ENABLE),
		   bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_INIT_DONE),
		   bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_POLICY_FLAGS),
		   bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_HITS),
		   bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_V6_HITS),
		   bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_FREED),
		   bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_MISS),
		   bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_V6_MISS),
		   bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_NONIP),
		   bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_FAKEIP),
		   bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_QUIC_DROP),
		   bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_VLAN),
		   bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_PPPOE),
		   bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_TXFULL),
		   bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_TCAM_HITS),
		   bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_TCAM_DROP),
		   bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_TCAM_BYPASS),
		   bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_TCAM_DIRECT),
		   bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_TCAM_QOS));
	seq_puts(s, "\nRunner Cores 0..7:\n");
	for (c = 0; c < BCM6856_RNR_NUM_CORES; c++) {
		void __iomem *cr = rnr + c * BCM6856_XRDP_RNR_STRIDE;

		if (!bcm6856_xrdp_rnr_is_powered(c)) {
			seq_printf(s, "  core%d: BPCM_POWERED_OFF\n", c);
			continue;
		}
		seq_printf(s, "  core%d: CFG_GLOBAL_CTRL=0x%08x CFG_PC_STS=0x%08x\n",
			   c,
			   readl_relaxed(cr + BCM6856_RNR_CFG_GLOBAL_CTRL),
			   readl_relaxed(cr + BCM6856_RNR_CFG_PC_STS));
	}

	seq_printf(s, "\nUBUS_SLV ISR=0x%08x ISM=0x%08x IER=0x%08x (rx_irq=%d use=%d cnt=%llu rx_irq1=%d cnt1=%llu)\n",
		   readl_relaxed(priv->xrdp + BCM6856_XRDP_UBUS_SLV_ISR),
		   readl_relaxed(priv->xrdp + BCM6856_XRDP_UBUS_SLV_ISM),
		   readl_relaxed(priv->xrdp + BCM6856_XRDP_UBUS_SLV_IER),
		   priv->rx_irq, priv->use_rx_irq ? 1 : 0, priv->rx_irq_count,
		   priv->rx_irq1, priv->rx_irq1_count);
	bcm6856_dump_block(s, "BBH_RX5", BCM6856_PHYS_XRDP + BCM6856_XRDP_BBH_RX5,
			   bbh_rx5);
	bcm6856_dump_block(s, "QM     ", BCM6856_PHYS_QM, priv->diag_qm);
	bcm6856_dump_block(s, "FPM    ", BCM6856_PHYS_FPM, priv->diag_fpm);
	bcm6856_dump_block(s, "CNPL   ", BCM6856_PHYS_CNPL, priv->diag_cnpl);
	bcm6856_dump_block(s, "NATC   ", BCM6856_PHYS_NATC, priv->diag_natc);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(bcm6856_runner_status);

static int bcm6856_wan_status_show(struct seq_file *s, void *unused)
{
	struct bcm6856_xrdp_priv *priv = s->private;
	void __iomem *rxw = bcm6856_bbh_rx_wan_regs(priv);
	void __iomem *txw = bcm6856_bbh_tx_wan_regs(priv);
	void __iomem *dma1 = bcm6856_dma1_regs(priv);
	void __iomem *sdma1 = bcm6856_sdma1_regs(priv);
	void __iomem *disp = bcm6856_dsptchr_regs(priv);
	struct bcm6856_port *pon = priv->ports[BCM6856_PORT_PON];
	struct bcm6856_pon_bbh_cnts c;
	u32 q;

	bcm6856_pon_sample_bbh_counters(priv, &c);

	seq_printf(s, "=== XRDP PON WAN State ===\n");
	seq_printf(s, "configured=%d mode=%u tx_en=%d def_flow=%u def_tcont=%u omci_flow=%u omci_tcont=%u\n",
		   priv->pon_configured ? 1 : 0, priv->pon_mode,
		   priv->pon_tx_en ? 1 : 0, priv->pon_def_flow,
		   priv->pon_def_tcont, priv->pon_omci_flow,
		   priv->pon_omci_tcont);
	if (pon)
		seq_printf(s, "pon0: open=%d link=%d speed=%d mtu=%u mac=%pM features=0x%llx\n",
			   pon->opened ? 1 : 0, pon->link, pon->speed,
			   pon->ndev->mtu, pon->ndev->dev_addr,
			   (unsigned long long)pon->ndev->features);
	seq_printf(s, "SW ctrl: rx_ploam=%llu rx_omci=%llu rx_oam=%llu tx_raw=%llu tx_raw_drop=%llu\n",
		   priv->pon_rx_ploam, priv->pon_rx_omci, priv->pon_rx_oam,
		   priv->pon_tx_raw_pkts, priv->pon_tx_raw_drops);

	seq_puts(s, "\n=== BBH_RX_WAN (0x82d95800) ===\n");
	seq_printf(s, "BBCFG=0x%08x DISPVIQ=0x%08x EXCLQCFG=0x%08x SDMACFG=0x%08x\n",
		   readl_relaxed(rxw + BCM6856_BBH_RX_BBCFG),
		   readl_relaxed(rxw + BCM6856_BBH_RX_DISPVIQ),
		   readl_relaxed(rxw + BCM6856_BBH_RX_EXCLQCFG),
		   readl_relaxed(rxw + BCM6856_BBH_RX_SDMACFG));
	seq_printf(s, "MACMODE=0x%08x ENABLE=0x%08x MINPKT0=0x%08x MAXPKT0=0x%08x SOP=0x%08x\n",
		   readl_relaxed(rxw + BCM6856_BBH_RX_MACMODE),
		   readl_relaxed(rxw + BCM6856_BBH_RX_ENABLE),
		   readl_relaxed(rxw + BCM6856_BBH_RX_MINPKT0),
		   readl_relaxed(rxw + BCM6856_BBH_RX_MAXPKT0),
		   readl_relaxed(rxw + BCM6856_BBH_RX_SOPOFFSET));
	seq_printf(s, "MINPKTSEL=0x%08x/0x%08x MAXPKTSEL=0x%08x/0x%08x\n",
		   readl_relaxed(rxw + BCM6856_BBH_RX_MINPKTSEL0),
		   readl_relaxed(rxw + BCM6856_BBH_RX_MINPKTSEL1),
		   readl_relaxed(rxw + BCM6856_BBH_RX_MAXPKTSEL0),
		   readl_relaxed(rxw + BCM6856_BBH_RX_MAXPKTSEL1));
	seq_printf(s, "PM: inpkt=%llu inploam=%llu tooshort=%llu toolong=%llu crc=%llu enc=%llu runt=%llu epontype=%llu\n",
		   c.rx_inpkt, c.rx_inploam, c.rx_tooshort, c.rx_toolong,
		   c.rx_crcerror, c.rx_encrypterror, c.rx_runterror,
		   c.rx_epontyperror);
	seq_printf(s, "PM drop: dispcong=%llu/%llu nosbpm=%llu/%llu nosdma=%llu/%llu dbg_crdt=0x%08x dbg_sdma=0x%08x dbg_drop=0x%08x\n",
		   c.rx_dispcong, c.rx_dispcong_ploam,
		   c.rx_nosbpmsbn, c.rx_nosbpmsbn_ploam,
		   c.rx_nosdmacd, c.rx_nosdmacd_ploam,
		   readl_relaxed(rxw + BCM6856_BBH_RX_DBG_CREDITCNT),
		   readl_relaxed(rxw + BCM6856_BBH_RX_DBG_SDMACNT),
		   readl_relaxed(rxw + BCM6856_BBH_RX_DBG_DROPSTATUS));

	seq_puts(s, "\n=== BBH_TX_WAN (0x82d92000) ===\n");
	seq_printf(s, "MACTYPE=0x%08x BBCFG_1=0x%08x BBCFG_2=0x%08x DDRCFG=0x%08x DFIFO=0x%08x\n",
		   readl_relaxed(txw + BCM6856_BBH_TX_MACTYPE),
		   readl_relaxed(txw + BCM6856_BBH_TX_BBCFG_1),
		   readl_relaxed(txw + BCM6856_BBH_TX_BBCFG_2),
		   readl_relaxed(txw + BCM6856_BBH_TX_DDR_CFG),
		   readl_relaxed(txw + BCM6856_BBH_TX_DFIFOCTRL));
	seq_printf(s, "RNRCFG_1=0x%08x RNRCFG_2=0x%08x DMACFG=0x%08x SDMACFG=0x%08x EPNCFG=0x%08x\n",
		   readl_relaxed(txw + BCM6856_BBH_TX_RNRCFG_1(0)),
		   readl_relaxed(txw + BCM6856_BBH_TX_RNRCFG_2(0)),
		   readl_relaxed(txw + BCM6856_BBH_TX_DMACFG),
		   readl_relaxed(txw + BCM6856_BBH_TX_SDMACFG),
		   readl_relaxed(txw + BCM6856_BBH_TX_WAN_EPNCFG));
	seq_printf(s, "DBG: ddrpd=%llu srampd=%llu pddrop=%llu ddrpkt=%llu srampkt=%llu ddrbyte=%llu srambyte=%llu flush=%llu lenerr=%llu gnnull=%llu\n",
		   c.tx_ddrpd, c.tx_srampd, c.tx_pddrop,
		   c.tx_ddrpkt, c.tx_srampkt, c.tx_ddrbyte, c.tx_srambyte,
		   c.tx_flushpkts, c.tx_lenerr, c.tx_getnextnull);

	seq_puts(s, "\n=== DMA1 (0x82d99c00) / SDMA1 (0x82d9a400) / DSPTCHR (0x82d80000) ===\n");
	seq_printf(s, "DMA1[0]:  wr=%u rd=%u src=0x%08x otf=0x%08x\n",
		   readl_relaxed(dma1 + BCM6856_DMA_NUM_OF_WRITES(0)),
		   readl_relaxed(dma1 + BCM6856_DMA_NUM_OF_READS(0)),
		   readl_relaxed(dma1 + BCM6856_DMA_PERIPH_SOURCE(0)),
		   readl_relaxed(dma1 + BCM6856_DMA_MAX_OTF));
	seq_printf(s, "SDMA1[0]: wr=%u rd=%u src=0x%08x otf=0x%08x\n",
		   readl_relaxed(sdma1 + BCM6856_DMA_NUM_OF_WRITES(0)),
		   readl_relaxed(sdma1 + BCM6856_DMA_NUM_OF_READS(0)),
		   readl_relaxed(sdma1 + BCM6856_DMA_PERIPH_SOURCE(0)),
		   readl_relaxed(sdma1 + BCM6856_DMA_MAX_OTF));
	seq_printf(s, "DSPTCHR:  VQ_EN=0x%08x Q_DEST=0x%08x FLL_AVAIL=%u LIM6=0x%08x LIM7=0x%08x CRDT6=0x%08x CRDT7=0x%08x QDES0=0x%03x QDES6=0x%03x QDES7=0x%03x\n",
		   readl_relaxed(disp + BCM6856_DSPTCHR_VQ_EN),
		   readl_relaxed(disp + BCM6856_DSPTCHR_Q_DEST),
		   readl_relaxed(disp + BCM6856_DSPTCHR_FLLDES_BUFAVAIL),
		   readl_relaxed(disp + BCM6856_DSPTCHR_Q_LIMITS(6)),
		   readl_relaxed(disp + BCM6856_DSPTCHR_Q_LIMITS(7)),
		   readl_relaxed(disp + BCM6856_DSPTCHR_CRDT_CFG(6)),
		   readl_relaxed(disp + BCM6856_DSPTCHR_CRDT_CFG(7)),
		   readl_relaxed(disp + BCM6856_DSPTCHR_QDES_HEAD(0)),
		   readl_relaxed(disp + BCM6856_DSPTCHR_QDES_HEAD(6)),
		   readl_relaxed(disp + BCM6856_DSPTCHR_QDES_HEAD(7)));
	seq_printf(s, "DSPTCHR MSK_Q[0..7]: %08x %08x %08x %08x %08x %08x %08x %08x\n",
		   readl_relaxed(disp + BCM6856_DSPTCHR_MASK_MSK_Q(0)),
		   readl_relaxed(disp + BCM6856_DSPTCHR_MASK_MSK_Q(1)),
		   readl_relaxed(disp + BCM6856_DSPTCHR_MASK_MSK_Q(2)),
		   readl_relaxed(disp + BCM6856_DSPTCHR_MASK_MSK_Q(3)),
		   readl_relaxed(disp + BCM6856_DSPTCHR_MASK_MSK_Q(4)),
		   readl_relaxed(disp + BCM6856_DSPTCHR_MASK_MSK_Q(5)),
		   readl_relaxed(disp + BCM6856_DSPTCHR_MASK_MSK_Q(6)),
		   readl_relaxed(disp + BCM6856_DSPTCHR_MASK_MSK_Q(7)));

	seq_puts(s, "\n=== Core 0 PON_TX_CFG (0x1a40) & Active T-CONT Seq ===\n");
	seq_printf(s, "PON_TX_CFG: flow=%u tcont=%u omci=%u mode=%u oam_q=%u omci_q=%u flags=0x%02x\n",
		   readb_relaxed(priv->bbh + BCM6856_BBH_PON_TX_CFG + 0),
		   readb_relaxed(priv->bbh + BCM6856_BBH_PON_TX_CFG + 1),
		   readb_relaxed(priv->bbh + BCM6856_BBH_PON_TX_CFG + 2),
		   readb_relaxed(priv->bbh + BCM6856_BBH_PON_TX_CFG + 3),
		   readb_relaxed(priv->bbh + BCM6856_BBH_PON_TX_CFG + 4),
		   readb_relaxed(priv->bbh + BCM6856_BBH_PON_TX_CFG + 5),
		   readb_relaxed(priv->bbh + BCM6856_BBH_PON_TX_CFG + 7));
	for (q = 0; q < BCM6856_PON_MAX_TCONTS; q++) {
		u8 hw = readb_relaxed(priv->bbh + BCM6856_BBH_WAN_TX_SEQ + q);
		u8 hc = readb_relaxed(priv->bbh + BCM6856_BBH_WAN_HOST_TX_CNT + q);
		u8 fc = readb_relaxed(priv->bbh + BCM6856_BBH_WAN_FP_TX_CNT + q);

		if (hw || hc || fc)
			seq_printf(s, "  tcont[%u]: host=%u fp=%u hw=%u inflight=%u\n",
				   q, hc, fc, hw, (u8)((hc + fc) - hw));
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(bcm6856_wan_status);

static int bcm6856_rnr_fw_reload_show(struct seq_file *s, void *unused)
{
	struct bcm6856_xrdp_priv *priv = s->private;
	char fw_src[sizeof(priv->fw_source)];
	size_t fw_sz;
	bool loaded;

	spin_lock_bh(&priv->hw_lock);
	strscpy(fw_src, priv->fw_source, sizeof(fw_src));
	fw_sz = priv->fw_size;
	loaded = priv->fw_loaded;
	spin_unlock_bh(&priv->hw_lock);

	seq_printf(s, "fw_loaded=%d fw_source=%s fw_size=%zu\n",
		   loaded ? 1 : 0,
		   fw_src[0] ? fw_src : "none",
		   fw_sz);
	return 0;
}

static int bcm6856_rnr_fw_reload_open(struct inode *inode, struct file *file)
{
	return single_open(file, bcm6856_rnr_fw_reload_show, inode->i_private);
}

static ssize_t bcm6856_rnr_fw_reload_write(struct file *file,
					     const char __user *ubuf,
					     size_t count, loff_t *ppos)
{
	struct seq_file *s = file->private_data;
	struct bcm6856_xrdp_priv *priv = s->private;
	char kbuf[32] = {};
	char *arg;
	bool trigger = false;
	int ret;

	if (!count || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, ubuf, count))
		return -EFAULT;
	arg = strim(kbuf);
	if (!strcmp(arg, "fastpath") || !strcmp(arg, "2")) {
		ret = bcm6856_xrdp_load_rnr_fw_name(priv,
						    BCM6856_RNR_FW_FASTPATH,
						    true);
		return ret ? ret : count;
	}
	if (!strcmp(arg, "bridge")) {
		ret = bcm6856_xrdp_load_rnr_fw_name(priv,
						    BCM6856_RNR_FW_NAME,
						    false);
		return ret ? ret : count;
	}
	ret = kstrtobool(arg, &trigger);
	if (ret)
		return ret;
	if (trigger) {
		ret = bcm6856_xrdp_load_rnr_fw(priv);
		if (ret)
			return ret;
	}
	return count;
}

static const struct file_operations bcm6856_rnr_fw_reload_fops = {
	.owner		= THIS_MODULE,
	.open		= bcm6856_rnr_fw_reload_open,
	.read		= seq_read,
	.write		= bcm6856_rnr_fw_reload_write,
	.llseek		= seq_lseek,
	.release	= single_release,
};

/* ------------------------------------------------------------------
 * /sys/kernel/bcm6856_xrdp/
 * ------------------------------------------------------------------ */

static struct bcm6856_xrdp_priv *bcm6856_sysfs_priv;

static ssize_t attached_running_show(struct kobject *kobj,
				     struct kobj_attribute *attr, char *buf)
{
	if (!bcm6856_sysfs_priv)
		return -ENODEV;
	return sysfs_emit(buf, "%d\n",
			  bcm6856_sysfs_priv->attached_running ? 1 : 0);
}
static struct kobj_attribute attr_attached_running = __ATTR_RO(attached_running);

static ssize_t fw_loaded_show(struct kobject *kobj,
			      struct kobj_attribute *attr, char *buf)
{
	if (!bcm6856_sysfs_priv)
		return -ENODEV;
	return sysfs_emit(buf, "%d\n", bcm6856_sysfs_priv->fw_loaded ? 1 : 0);
}
static struct kobj_attribute attr_fw_loaded = __ATTR_RO(fw_loaded);

static ssize_t fw_source_show(struct kobject *kobj,
			      struct kobj_attribute *attr, char *buf)
{
	struct bcm6856_xrdp_priv *priv = bcm6856_sysfs_priv;
	char fw_src[sizeof(priv->fw_source)];

	if (!priv)
		return -ENODEV;
	spin_lock_bh(&priv->hw_lock);
	strscpy(fw_src, priv->fw_source, sizeof(fw_src));
	spin_unlock_bh(&priv->hw_lock);
	return sysfs_emit(buf, "%s\n", fw_src[0] ? fw_src : "none");
}
static struct kobj_attribute attr_fw_source = __ATTR_RO(fw_source);

static ssize_t offload_enabled_show(struct kobject *kobj,
				    struct kobj_attribute *attr, char *buf)
{
	if (!bcm6856_sysfs_priv)
		return -ENODEV;
	return sysfs_emit(buf, "%u\n", bcm6856_sysfs_priv->rnr_offload_enabled);
}

static ssize_t offload_enabled_store(struct kobject *kobj,
				     struct kobj_attribute *attr,
				     const char *buf, size_t count)
{
	u32 val;
	int ret;

	if (!bcm6856_sysfs_priv)
		return -ENODEV;
	ret = kstrtou32(buf, 0, &val);
	if (ret)
		return ret;
	ret = bcm6856_xrdp_set_fastpath(val != 0);
	if (ret)
		return ret;
	return count;
}
static struct kobj_attribute attr_offload_enabled = __ATTR_RW(offload_enabled);

static ssize_t poll_interval_ns_show(struct kobject *kobj,
				     struct kobj_attribute *attr, char *buf)
{
	if (!bcm6856_sysfs_priv)
		return -ENODEV;
	return sysfs_emit(buf, "%llu\n", bcm6856_sysfs_priv->poll_interval_ns);
}
static struct kobj_attribute attr_poll_interval_ns = __ATTR_RO(poll_interval_ns);

static ssize_t core0_ctrl_show(struct kobject *kobj,
			       struct kobj_attribute *attr, char *buf)
{
	void __iomem *rnr;

	if (!bcm6856_sysfs_priv)
		return -ENODEV;
	rnr = bcm6856_sysfs_priv->xrdp + BCM6856_XRDP_RNR_REGS;
	return sysfs_emit(buf, "0x%08x\n",
			  readl_relaxed(rnr + BCM6856_RNR_CFG_GLOBAL_CTRL));
}
static struct kobj_attribute attr_core0_ctrl = __ATTR_RO(core0_ctrl);

static ssize_t core0_pc_show(struct kobject *kobj,
			     struct kobj_attribute *attr, char *buf)
{
	void __iomem *rnr;

	if (!bcm6856_sysfs_priv)
		return -ENODEV;
	rnr = bcm6856_sysfs_priv->xrdp + BCM6856_XRDP_RNR_REGS;
	return sysfs_emit(buf, "0x%08x\n",
			  readl_relaxed(rnr + BCM6856_RNR_CFG_PC_STS));
}
static struct kobj_attribute attr_core0_pc = __ATTR_RO(core0_pc);

static ssize_t fastpath_stats_show(struct kobject *kobj,
				   struct kobj_attribute *attr, char *buf)
{
	struct bcm6856_xrdp_priv *priv = bcm6856_sysfs_priv;

	if (!priv || !priv->bbh)
		return -ENODEV;
	return sysfs_emit(buf,
			  "enable=%u init_done=%u policy=0x%x hits=%u v6_hits=%u freed=%u miss=%u v6_miss=%u nonip=%u fakeip=%u quic_drop=%u vlan=%u pppoe=%u txfull=%u tcam_hits=%u tcam_drop=%u tcam_bypass=%u tcam_direct=%u tcam_qos=%u\n",
			  bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_ENABLE),
			  bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_INIT_DONE),
			  bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_POLICY_FLAGS),
			  bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_HITS),
			  bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_V6_HITS),
			  bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_FREED),
			  bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_MISS),
			  bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_V6_MISS),
			  bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_NONIP),
			  bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_FAKEIP),
			  bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_QUIC_DROP),
			  bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_VLAN),
			  bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_PPPOE),
			  bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_TXFULL),
			  bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_TCAM_HITS),
			  bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_TCAM_DROP),
			  bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_TCAM_BYPASS),
			  bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_TCAM_DIRECT),
			  bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_TCAM_QOS));
}
static struct kobj_attribute attr_fastpath_stats = __ATTR_RO(fastpath_stats);

static ssize_t fp_policy_show(struct kobject *kobj,
			      struct kobj_attribute *attr, char *buf)
{
	struct bcm6856_xrdp_priv *priv = bcm6856_sysfs_priv;
	u32 flags;

	if (!priv)
		return -ENODEV;
	spin_lock_bh(&priv->hw_lock);
	flags = priv->fp_policy_flags;
	spin_unlock_bh(&priv->hw_lock);
	return sysfs_emit(buf, "0x%x\n", flags);
}

static ssize_t fp_policy_store(struct kobject *kobj,
			       struct kobj_attribute *attr,
			       const char *buf, size_t count)
{
	struct bcm6856_xrdp_priv *priv = bcm6856_sysfs_priv;
	u32 val;
	int ret;

	if (!priv || !priv->bbh)
		return -ENODEV;
	ret = kstrtou32(buf, 0, &val);
	if (ret)
		return ret;
	val &= (BCM6856_FP_POLICY_FAKEIP_BYPASS |
		BCM6856_FP_POLICY_DROP_QUIC |
		BCM6856_FP_POLICY_IPV6_FP);
	spin_lock_bh(&priv->hw_lock);
	priv->fp_policy_flags = (priv->fp_policy_flags & BCM6856_FP_POLICY_TCAM_EN) | val;
	bcm6856_be32_write(priv->fp_policy_flags,
			   priv->bbh + BCM6856_BBH_FP_POLICY_FLAGS);
	wmb();
	spin_unlock_bh(&priv->hw_lock);
	return count;
}
static struct kobj_attribute attr_fp_policy = __ATTR_RW(fp_policy);

static struct attribute *bcm6856_rnr_attrs[] = {
	&attr_attached_running.attr,
	&attr_fw_loaded.attr,
	&attr_fw_source.attr,
	&attr_offload_enabled.attr,
	&attr_fastpath_stats.attr,
	&attr_fp_policy.attr,
	&attr_poll_interval_ns.attr,
	&attr_core0_ctrl.attr,
	&attr_core0_pc.attr,
	NULL,
};

static const struct attribute_group bcm6856_rnr_attr_group = {
	.attrs = bcm6856_rnr_attrs,
};

int bcm6856_debug_init(struct bcm6856_xrdp_priv *priv)
{
	int ret;

	priv->diag_qm = devm_ioremap(priv->dev, BCM6856_PHYS_QM,
				     BCM6856_DIAG_BLOCK_SIZE);
	priv->diag_fpm = priv->fpm ? priv->fpm :
			 devm_ioremap(priv->dev, BCM6856_PHYS_FPM,
				      BCM6856_DIAG_BLOCK_SIZE);
	priv->diag_cnpl = devm_ioremap(priv->dev, BCM6856_PHYS_CNPL,
				       BCM6856_DIAG_BLOCK_SIZE);
	priv->diag_natc = devm_ioremap(priv->dev, BCM6856_PHYS_NATC,
				       BCM6856_DIAG_BLOCK_SIZE);

	priv->dbg_dir = debugfs_create_dir("xrdp", NULL);
	if (!IS_ERR_OR_NULL(priv->dbg_dir)) {
		debugfs_create_file("sbpm_status", 0444, priv->dbg_dir, priv,
				    &bcm6856_sbpm_status_fops);
		debugfs_create_file("ports_status", 0444, priv->dbg_dir, priv,
				    &bcm6856_ports_status_fops);
		debugfs_create_file("serdes_yt8821", 0444, priv->dbg_dir, priv,
				    &bcm6856_serdes_yt8821_fops);
		debugfs_create_file("runner_status", 0444, priv->dbg_dir, priv,
				    &bcm6856_runner_status_fops);
		debugfs_create_file("wan_status", 0444, priv->dbg_dir, priv,
				    &bcm6856_wan_status_fops);
		debugfs_create_file("rnr_fw_reload", 0644, priv->dbg_dir, priv,
				    &bcm6856_rnr_fw_reload_fops);
	}

	bcm6856_sysfs_priv = priv;
	priv->rnr_kobj = kobject_create_and_add("bcm6856_xrdp", kernel_kobj);
	if (!priv->rnr_kobj) {
		bcm6856_sysfs_priv = NULL;
		debugfs_remove_recursive(priv->dbg_dir);
		priv->dbg_dir = NULL;
		return -ENOMEM;
	}

	ret = sysfs_create_group(priv->rnr_kobj, &bcm6856_rnr_attr_group);
	if (ret) {
		kobject_put(priv->rnr_kobj);
		priv->rnr_kobj = NULL;
		bcm6856_sysfs_priv = NULL;
		debugfs_remove_recursive(priv->dbg_dir);
		priv->dbg_dir = NULL;
		return ret;
	}

	return 0;
}

void bcm6856_debug_remove(struct bcm6856_xrdp_priv *priv)
{
	if (priv->rnr_kobj) {
		sysfs_remove_group(priv->rnr_kobj, &bcm6856_rnr_attr_group);
		kobject_put(priv->rnr_kobj);
		priv->rnr_kobj = NULL;
	}
	bcm6856_sysfs_priv = NULL;

	debugfs_remove_recursive(priv->dbg_dir);
	priv->dbg_dir = NULL;
}
