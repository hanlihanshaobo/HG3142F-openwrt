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
	static const u32 port_order[] = { 5, 2, 1, 0 };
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
		void __iomem *conf = bcm6856_umac_conf(priv, p);
		void __iomem *mib = bcm6856_umac_mib(priv, p);
		void __iomem *top = bcm6856_umac_top(priv, p);
		u8 hw_seq = readb_relaxed(priv->bbh + BCM6856_BBH_TX_SEQ + p);
		u8 sw_cnt = readb_relaxed(priv->bbh + BCM6856_BBH_HOST_TX_CNT + p);
		u8 fp_cnt = readb_relaxed(priv->bbh + BCM6856_BBH_FP_TX_CNT + p);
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

	seq_puts(s, "\n=== Motorcomm YT8821C (ext MDIO 7) ===\n");
	seq_printf(s, "BMCR (0x00):     0x%04x\n",
		   bcm6856_mdio5_read_c22(&priv->mdio,
					  BCM6856_YT8821_MDIO_ADDR, 0x00) & 0xffff);
	seq_printf(s, "BMSR (0x01):     0x%04x\n",
		   bcm6856_mdio5_read_c22(&priv->mdio,
					  BCM6856_YT8821_MDIO_ADDR, 0x01) & 0xffff);
	seq_printf(s, "PHYSID1 (0x02):  0x%04x\n",
		   bcm6856_mdio5_read_c22(&priv->mdio,
					  BCM6856_YT8821_MDIO_ADDR, 0x02) & 0xffff);
	seq_printf(s, "PHYSID2 (0x03):  0x%04x\n",
		   bcm6856_mdio5_read_c22(&priv->mdio,
					  BCM6856_YT8821_MDIO_ADDR, 0x03) & 0xffff);
	seq_printf(s, "PHYSR (0x11):    0x%04x\n",
		   bcm6856_mdio5_read_c22(&priv->mdio,
					  BCM6856_YT8821_MDIO_ADDR, 0x11) & 0xffff);
	seq_printf(s, "EXT 0xa000:      0x%04x\n",
		   yt8821_dbg_read_ext(&priv->mdio, 0xa000U) & 0xffff);
	seq_printf(s, "EXT 0xa001:      0x%04x\n",
		   yt8821_dbg_read_ext(&priv->mdio, 0xa001U) & 0xffff);
	seq_printf(s, "EXT 0x0027:      0x%04x\n",
		   yt8821_dbg_read_ext(&priv->mdio, 0x0027U) & 0xffff);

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
