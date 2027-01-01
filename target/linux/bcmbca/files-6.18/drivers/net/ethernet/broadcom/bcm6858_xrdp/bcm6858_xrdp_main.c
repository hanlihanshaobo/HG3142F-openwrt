// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Broadcom BCM68580 Rev B0 (Sony NSD-G3000T) XRDP / LPORT Ethernet driver.
 *
 * Pure open-source Linux 6.18 driver (ZERO proprietary binary blobs):
 *   - eth0 (LPORT 0 -> BBH 4 [SWAPPED!], XLIF 0): 1G QEGPHY C22 MDIO 1
 *   - eth1 (LPORT 1 -> BBH 1,            XLIF 1): 1G QEGPHY C22 MDIO 2
 *   - eth2 (LPORT 2 -> BBH 2,            XLIF 2): 1G QEGPHY C22 MDIO 3
 *   - eth3 (LPORT 4 -> BBH 0 [SWAPPED!], XLIF 4): 10G BCM84891L B0 C45 MDIO 0x1e
 *     (Merlin Dual SerDes 0 Lane 1 XFI, GPIO 55 HIGH, mandatory MDI pair-swap)
 *   - pon0 (logical port 6 -> WAN BBH 8 @ 0x80170000 / 0x80172000)
 *
 * Registers its struct bcm685xx_xrdp_backend_ops into bcm685xx_xrdp_core so
 * both BCM68560 (TEWA-1108V) and BCM68580 (Sony NSD-G3000T) coexist cleanly
 * in one kernel image with zero duplicate symbols.
 */

#include <linux/bcm6856_xrdp_offload.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/errno.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/firmware.h>
#include <linux/hrtimer.h>
#include <linux/if_vlan.h>
#include <linux/in.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/jiffies.h>
#include <linux/kobject.h>
#include <linux/log2.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_mdio.h>
#include <linux/of_net.h>
#include <linux/of_reserved_mem.h>
#include <linux/phy.h>
#include <linux/platform_device.h>
#include <linux/rtnetlink.h>
#include <linux/seq_file.h>
#include <linux/skbuff.h>
#include <linux/sysfs.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>
#include <net/checksum.h>

#include "bcm6858_xrdp.h"
#include "bcm6858_rnr_bridge_fw.h"

#define BCM6858_POLL_FAST_NS		50000ULL
#define BCM6858_SBPM_MAX_SPINS		2000
#define BCM6858_FP_POLICY_FAKEIP_BYPASS	BIT(0)
#define BCM6858_FP_POLICY_DROP_QUIC	BIT(1)
#define BCM6858_FP_POLICY_IPV6_FP	BIT(2)
#define BCM6858_FP_POLICY_TCAM_EN	BIT(3)
#define BCM6858_FP_POLICY_DEFAULT	(BCM6858_FP_POLICY_FAKEIP_BYPASS | \
					 BCM6858_FP_POLICY_IPV6_FP)

static DEFINE_MUTEX(bcm6858_offload_lock);

static void bcm6858_dpi_tap_rx(struct bcm6858_xrdp_priv *priv, u8 src_port,
			       const u8 *data, u32 len);
static void bcm6858_fdb_tap_rx(struct bcm6858_xrdp_priv *priv,
			       struct bcm6858_port *port, u8 q_idx,
			       const u8 *data, u32 len);
static bool bcm6858_netflow_tap_pkt(struct bcm6858_xrdp_priv *priv, u8 port_id,
				    const u8 *data, u32 len, bool is_rx);
static void bcm6858_hw_tap_pkt(struct bcm6858_xrdp_priv *priv, u8 port_id,
			       const u8 *data, u32 len);
static void bcm6858_pon_sync_c1_cfg_locked(struct bcm6858_xrdp_priv *priv);
static const struct bcm6856_rnr_offload_ops __rcu *bcm6858_offload_ops;
static DEFINE_MUTEX(bcm6858_pon_ops_lock);
static const struct bcm6856_xrdp_pon_ops __rcu *bcm6858_pon_ops;
static u32 bcm6858_policer_mask;
static struct bcm6858_xrdp_priv *g_bcm6858_priv;
static DEFINE_SPINLOCK(bcm6858_reg_lock);

struct bcm6858_port_def {
	const char *label;
	u32 lport_id;
	u32 phy_addr;
	u32 mac_inc;
	phy_interface_t mode;
	bool is_10g;
};

static const struct bcm6858_port_def bcm6858_default_ports[] = {
	{ "eth0", 0, 1,    0, PHY_INTERFACE_MODE_GMII, false },
	{ "eth1", 1, 2,    1, PHY_INTERFACE_MODE_GMII, false },
	{ "eth2", 2, 3,    2, PHY_INTERFACE_MODE_GMII, false },
	{ "eth3", 4, 0x1e, 3, PHY_INTERFACE_MODE_10GBASER, true },
};

struct bcm6858_lan_hw_cfg {
	u8 lport;
	u8 bbh;
	u8 rx_bb_id;
	u8 tx_bb_id;
	u8 dma_slot;
	u16 sdma_addr;
	u16 sdma_cfg;
	u32 tx_dmacfg;
	u32 tx_dfifo;
	u32 tx_thresh;
	u8 dma_wr;
	u8 dma_rd;
	u16 dma_uth;
};

/* Silicon-verified Sony NSD-G3000T (968580XREF) XRDP BBH/DMA1/SDMA1 table */
static const struct bcm6858_lan_hw_cfg bcm6858_lan_hw[] = {
	{
		.lport = 0, .bbh = 4, .rx_bb_id = 39, .tx_bb_id = 40,
		.dma_slot = 3, .sdma_addr = 0x1a1a, .sdma_cfg = 0x0606,
		.tx_dmacfg = 0x000c0334U, .tx_dfifo = 0x12047c5eU,
		.tx_thresh = 0x00490100U, .dma_wr = 6, .dma_rd = 12,
		.dma_uth = 0x0203,
	},
	{
		.lport = 1, .bbh = 1, .rx_bb_id = 33, .tx_bb_id = 34,
		.dma_slot = 1, .sdma_addr = 0x0e0e, .sdma_cfg = 0x0606,
		.tx_dmacfg = 0x000c031cU, .tx_dfifo = 0x12047c5eU,
		.tx_thresh = 0x00490100U, .dma_wr = 6, .dma_rd = 12,
		.dma_uth = 0x0203,
	},
	{
		.lport = 2, .bbh = 2, .rx_bb_id = 35, .tx_bb_id = 36,
		.dma_slot = 2, .sdma_addr = 0x1414, .sdma_cfg = 0x0606,
		.tx_dmacfg = 0x000c0328U, .tx_dfifo = 0x12047c5eU,
		.tx_thresh = 0x00490100U, .dma_wr = 6, .dma_rd = 12,
		.dma_uth = 0x0203,
	},
	{
		.lport = 4, .bbh = 0, .rx_bb_id = 31, .tx_bb_id = 32,
		.dma_slot = 0, .sdma_addr = 0x0000, .sdma_cfg = 0x0e0e,
		.tx_dmacfg = 0x00100700U, .tx_dfifo = 0x1805fcbfU,
		.tx_thresh = 0x009f015fU, .dma_wr = 14, .dma_rd = 28,
		.dma_uth = 0x0608,
	},
};

/* Verified BCM68580 BB_ID lookup tables indexed by LPORT/EMAC port 0..7 */
static const u8 bcm6858_emac_to_bb_id_rx[BCM6858_MAX_LPORT_PORTS] = {
	39, 33, 35, 37, 31, 41, 43, 51,
};

static const u8 bcm6858_emac_to_bb_id_tx[BCM6858_MAX_LPORT_PORTS] = {
	40, 34, 36, 38, 32, 42, 44, 52,
};

static const struct net_device_ops bcm6858_netdev_ops;

/* ------------------------------------------------------------------
 * SBPM (0x82d2c000, 4092 BNs in 512 KiB PSRAM 0x82600000) helpers
 * ------------------------------------------------------------------ */

static inline void __iomem *bcm6858_sbpm_regs(struct bcm6858_xrdp_priv *priv)
{
	return priv->xrdp + BCM6858_XRDP_SBPM;
}

static inline void __iomem *bcm6858_ubus_slv(struct bcm6858_xrdp_priv *priv)
{
	return priv->xrdp + BCM6858_XRDP_UBUS_SLV;
}

static inline void __iomem *bcm6858_bbh_tx(struct bcm6858_xrdp_priv *priv, u32 bbh)
{
	return priv->xrdp + BCM6858_XRDP_BBH_TX(bbh);
}

static inline void __iomem *bcm6858_bbh_rx(struct bcm6858_xrdp_priv *priv, u32 bbh)
{
	return priv->xrdp + BCM6858_XRDP_BBH_RX(bbh);
}

static int bcm6858_sbpm_init(struct bcm6858_xrdp_priv *priv)
{
	void __iomem *sbpm = bcm6858_sbpm_regs(priv);
	u32 v;
	int ret;

	/* 4092 usable 128B BNs (0..4091 = 0xffb) in 512 KiB PSRAM */
	writel_relaxed((BCM6858_SBPM_MAX_BNS - 1U) << 14,
		       sbpm + BCM6858_SBPM_INIT_FREE_LIST);
	wmb();

	ret = readl_poll_timeout(sbpm + BCM6858_SBPM_INIT_FREE_LIST, v,
				 (v & BCM6858_SBPM_STAT_RDY) &&
				 !(v & BCM6858_SBPM_STAT_BUSY),
				 10, 50000);
	if (ret)
		dev_warn(priv->dev, "SBPM free-list init timeout (0x%08x)\n", v);

	writel_relaxed(0x00400fc0U, sbpm + BCM6858_SBPM_GL_TRSH);
	writel_relaxed(0x00200fa0U, sbpm + BCM6858_SBPM_UG0_TRSH);
	writel_relaxed(0x00200fa0U, sbpm + BCM6858_SBPM_UG1_TRSH);
	writel_relaxed(0x00200f80U, sbpm + BCM6858_SBPM_UG0_EXCL_HIGH_TRSH);
	writel_relaxed(0x00200f80U, sbpm + BCM6858_SBPM_UG1_EXCL_HIGH_TRSH);
	writel_relaxed(0x00200f00U, sbpm + BCM6858_SBPM_UG0_EXCL_LOW_TRSH);
	writel_relaxed(0x00200f00U, sbpm + BCM6858_SBPM_UG1_EXCL_LOW_TRSH);
	/*
	 * Unify all 64 SBPM source addresses (BBH_RX, BBH_TX, RNR, DSPTCHR,
	 * CPU SA=0x3f) into UG0 so CPU frees of RX BNs and BBH_TX frees of
	 * fastpath RX BNs never stall on BCM68580's split UG0/UG1 reset map.
	 */
	writel_relaxed(0U, sbpm + BCM6858_SBPM_UG_MAP_LOW);
	writel_relaxed(0U, sbpm + BCM6858_SBPM_UG_MAP_HIGH);
	writel_relaxed(0U, sbpm + BCM6858_SBPM_UG_BAC_MAX);
	writel_relaxed(0xffffffffU, sbpm + BCM6858_SBPM_ISR);
	wmb();
	return ret;
}

static int bcm6858_sbpm_free_wait(struct bcm6858_xrdp_priv *priv)
{
	void __iomem *sbpm = bcm6858_sbpm_regs(priv);
	u32 v = 0;
	int i;

	if (!priv->sbpm_free_pending)
		return 0;

	priv->sbpm_free_pending = false;
	for (i = 0; i < BCM6858_SBPM_MAX_SPINS; i++) {
		v = readl_relaxed(sbpm + BCM6858_SBPM_FREE_STAT);
		if ((v & BCM6858_SBPM_STAT_RDY) && !(v & BCM6858_SBPM_STAT_BUSY))
			return (v & BCM6858_SBPM_STAT_ACK) ? 0 : -EIO;
		cpu_relax();
	}
	return -ETIMEDOUT;
}

static int bcm6858_sbpm_free_async(struct bcm6858_xrdp_priv *priv, u16 bn)
{
	void __iomem *sbpm = bcm6858_sbpm_regs(priv);

	if (bn >= BCM6858_SBPM_MAX_BNS)
		return -EINVAL;

	if (priv->sbpm_free_pending)
		bcm6858_sbpm_free_wait(priv);

	dma_rmb();
	writel_relaxed(BCM6858_SBPM_FREE_CMD | (bn & BCM6858_SBPM_BN_MASK),
		       sbpm + BCM6858_SBPM_FREE);
	priv->sbpm_free_bn = bn;
	priv->sbpm_free_pending = true;
	return 0;
}

static int bcm6858_sbpm_alloc_single(struct bcm6858_xrdp_priv *priv, u32 len,
				     u32 offset, const u8 *src, u16 *bn_out)
{
	void __iomem *sbpm = bcm6858_sbpm_regs(priv);
	u32 v = 0, n;
	int i;

	if (offset >= BCM6858_SBPM_BLK_SIZE)
		return -EINVAL;

	if (priv->sbpm_free_pending)
		bcm6858_sbpm_free_wait(priv);

	mb();
	writel_relaxed(BCM6858_SBPM_ALLOC_CMD, sbpm + BCM6858_SBPM_ALLOC);
	wmb();

	for (i = 0; i < BCM6858_SBPM_MAX_SPINS; i++) {
		v = readl_relaxed(sbpm + BCM6858_SBPM_ALLOC_STAT);
		if ((v & BCM6858_SBPM_STAT_RDY) && !(v & BCM6858_SBPM_STAT_BUSY))
			break;
		cpu_relax();
	}

	if (i == BCM6858_SBPM_MAX_SPINS || !(v & BCM6858_SBPM_STAT_ACK)) {
		*bn_out = BCM6858_SBPM_NULL;
		return -ENOMEM;
	}

	*bn_out = (v >> 1) & BCM6858_SBPM_BN_MASK;
	if (*bn_out >= BCM6858_SBPM_MAX_BNS)
		return -ERANGE;

	n = min_t(u32, len, BCM6858_SBPM_BLK_SIZE - offset);
	memcpy((void __force *)(priv->psram + ((u32)*bn_out << 7) + offset),
	       src, n);
	wmb();
	return 0;
}

static int bcm6858_sbpm_free(struct bcm6858_xrdp_priv *priv, u16 bn)
{
	int ret;

	ret = bcm6858_sbpm_free_async(priv, bn);
	if (ret)
		return ret;
	return bcm6858_sbpm_free_wait(priv);
}

static int bcm6858_sbpm_alloc_chain(struct bcm6858_xrdp_priv *priv, u32 len,
				    const u8 *src, u16 *first_out,
				    u16 *last_out, u8 *nblk_out)
{
	void __iomem *sbpm = bcm6858_sbpm_regs(priv);
	u16 first, prev, nb;
	u8 nblk = 1;
	u32 rem;
	int ret;

	ret = bcm6858_sbpm_alloc_single(priv, len, 0, src, &first);
	if (ret)
		return ret;

	prev = first;
	if (len <= BCM6858_SBPM_BLK_SIZE) {
		*first_out = first;
		*last_out = first;
		*nblk_out = 1;
		return 0;
	}

	rem = len - BCM6858_SBPM_BLK_SIZE;
	src += BCM6858_SBPM_BLK_SIZE;

	while (rem > 0) {
		u32 v = 0;
		int i;

		if (nblk >= BCM6858_MAX_RX_BLOCKS) {
			bcm6858_sbpm_free(priv, first);
			return -EMSGSIZE;
		}
		ret = bcm6858_sbpm_alloc_single(priv, rem, 0, src, &nb);
		if (ret) {
			bcm6858_sbpm_free(priv, first);
			return ret;
		}

		/* Bit 14 = ack_req; bit 15 = pointed_bn_is_null (MUST be 0!) */
		writel_relaxed(((u32)nb << 16) | BCM6858_SBPM_LINK_VALID |
			       (prev & BCM6858_SBPM_BN_MASK),
			       sbpm + BCM6858_SBPM_LINK);
		wmb();
		for (i = 0; i < BCM6858_SBPM_MAX_SPINS; i++) {
			v = readl_relaxed(sbpm + BCM6858_SBPM_LINK_STAT);
			if ((v & BCM6858_SBPM_STAT_RDY) &&
			    !(v & BCM6858_SBPM_STAT_BUSY))
				break;
			cpu_relax();
		}
		if (i == BCM6858_SBPM_MAX_SPINS || !(v & BCM6858_SBPM_STAT_ACK)) {
			bcm6858_sbpm_free(priv, nb);
			bcm6858_sbpm_free(priv, first);
			return -EIO;
		}

		prev = nb;
		nblk++;
		if (rem <= BCM6858_SBPM_BLK_SIZE)
			break;
		rem -= BCM6858_SBPM_BLK_SIZE;
		src += BCM6858_SBPM_BLK_SIZE;
	}

	*first_out = first;
	*last_out = prev;
	*nblk_out = nblk;
	return 0;
}

static inline void bcm6858_sbpm_next_issue(struct bcm6858_xrdp_priv *priv,
					   u16 bn)
{
	writel_relaxed(bn & BCM6858_SBPM_BN_MASK,
		       bcm6858_sbpm_regs(priv) + BCM6858_SBPM_NEXT);
}

static u16 bcm6858_sbpm_next_collect(struct bcm6858_xrdp_priv *priv)
{
	void __iomem *sbpm = bcm6858_sbpm_regs(priv);
	u32 v = 0;
	int i;

	for (i = 0; i < BCM6858_SBPM_MAX_SPINS; i++) {
		v = readl_relaxed(sbpm + BCM6858_SBPM_NEXT_STAT);
		if ((v & BCM6858_SBPM_STAT_RDY) && !(v & BCM6858_SBPM_STAT_BUSY))
			break;
		cpu_relax();
	}
	if (i == BCM6858_SBPM_MAX_SPINS || !(v & BCM6858_SBPM_STAT_ACK) ||
	    (v & BCM6858_SBPM_NEXT_EOC))
		return BCM6858_SBPM_NULL;

	return (v >> 1) & BCM6858_SBPM_BN_MASK;
}

static int bcm6858_sbpm_copy_chain(struct bcm6858_xrdp_priv *priv,
				   u16 first_bn, u8 *dst, u32 len)
{
	const u8 __force *base = (const u8 __force *)priv->psram;
	u16 bn = first_bn;
	u32 off, n;
	bool next_issued = false;
	int blks;

	if (!len || len > BCM6858_MAX_FRAME || first_bn >= BCM6858_SBPM_MAX_BNS)
		return -EINVAL;

	/* Overlap SBPM_NEXT(block k) lookup with Normal-NC memcpy(block k) */
	dma_rmb();
	n = min_t(u32, len, BCM6858_BBH_RX_FIRST_BYTES);
	if (len > n) {
		bcm6858_sbpm_next_issue(priv, bn);
		next_issued = true;
	}
	memcpy(dst, base + ((u32)bn << 7) + BCM6858_BBH_RX_HDR_OFF, n);
	off = n;

	for (blks = 0; blks < BCM6858_MAX_RX_BLOCKS && off < len; blks++) {
		if (!next_issued)
			bcm6858_sbpm_next_issue(priv, bn);
		bn = bcm6858_sbpm_next_collect(priv);
		next_issued = false;
		if (bn >= BCM6858_SBPM_MAX_BNS)
			return -EIO;
		n = min_t(u32, len - off, BCM6858_SBPM_BLK_SIZE);
		if (off + n < len) {
			bcm6858_sbpm_next_issue(priv, bn);
			next_issued = true;
		}
		memcpy(dst + off, base + ((u32)bn << 7), n);
		off += n;
	}

	return (off < len) ? -EMSGSIZE : 0;
}

/* ------------------------------------------------------------------
 * FPM (0x82a00000), DSPTCHR (0x82d20000), DMA/SDMA, UBUS, XLIF, BBH
 * ------------------------------------------------------------------ */

static void bcm6858_fpm_free_token(struct bcm6858_xrdp_priv *priv,
				   u32 fpm_idx, u32 len)
{
	u32 tok;

	if (!priv->fpm)
		return;
	tok = BIT(31) | ((fpm_idx & 0x1ffffU) << 12) | (len & 0xfffU);
	writel_relaxed(tok, priv->fpm + BCM6858_FPM_ALLOC_POOL2);
	wmb();
}

static void bcm6858_rnr_quads_init(struct bcm6858_xrdp_priv *priv)
{
	u32 win0_attr = (bcm6858_ubus4_ddr_size_bits() << 8) | 0x000a0002U;
	u32 win1_base = 0U, win1_attr = 0U;
	unsigned int q;

	if (priv->fpm_tx_ready && priv->fpm_size >= SZ_1M &&
	    is_power_of_2(priv->fpm_size)) {
		win1_base = (u32)(priv->fpm_phys >> 8);
		win1_attr = ((u32)ilog2(priv->fpm_size) << 8) | 0x00020002U;
	}

	/*
	 * Stock rdpa.ko _data_path_init + drv_rnr_quad_ubus_decode_wnd_cfg:
	 * Initialize ALL 4 Runner Quads (0x82288000 + q * 0x100000) after
	 * BPCM reset so Quad 1..3 workers (e.g. Core 4 hash_l2_fdb) and
	 * Core 0 DMA windows have valid arbitration, flow-control tokens,
	 * coherent Win0 (full DDR via BIU) and non-coherent Win1 (FPM exclude).
	 */
	for (q = 0; q < BCM6858_RNR_NUM_QUADS; q++) {
		void __iomem *quad;

		if (q == 0U) {
			quad = priv->rnr_regs0 + BCM6858_RNR_QUAD0_OFF;
		} else {
			quad = ioremap(BCM6858_PHYS_RNR_QUAD0 +
				       (unsigned long)q * BCM6858_RNR_QUAD_STRIDE,
				       0x1000U);
			if (!quad)
				continue;
		}

		if (q == 0U) {
			writel_relaxed(0x20073c8fU, quad + 0x0404U);
			writel_relaxed(0x00570021U, quad + 0x0440U);
			writel_relaxed(0x00018008U, quad + 0x0400U);
		}
		writel_relaxed(0x00000f20U, quad + 0x0570U);
		writel_relaxed(0x00000020U, quad + 0x0500U);
		writel_relaxed(0x00000001U, quad + 0x0850U);
		writel_relaxed(0x00000008U, quad + 0x0840U);
		writel_relaxed(0x00000008U, quad + 0x0844U);
		writel_relaxed(0x00000008U, quad + 0x0848U);
		writel_relaxed(0x00000008U, quad + 0x084cU);

		/* RNR_QUAD UBUS_DECODE_CFG Win0 (+0xa50..+0xa58) & Win1 (+0xa5c..+0xa64) */
		writel_relaxed(0U, quad + 0x0a50U);
		writel_relaxed(0U, quad + 0x0a54U);
		writel_relaxed(win0_attr, quad + 0x0a58U);
		writel_relaxed(win1_base, quad + 0x0a5cU);
		writel_relaxed(win1_base, quad + 0x0a60U);
		writel_relaxed(win1_attr, quad + 0x0a64U);
		/*
		 * RNR_QUAD UBUS_DECODE_CFG Win2 (+0xa68..+0xa70) -> PCIe0 (0xc0000000,
		 * 256 MiB, UBUS4 port_id=8, non-cacheable) & Win3 (+0xa74..+0xa7c) ->
		 * PCIe2 (0xe0000000, 256 MiB, UBUS4 port_id=9, non-cacheable) for
		 * Runner-to-BCM43684 WFO doorbell / BAR0 outbound UBUS4 transactions.
		 */
		writel_relaxed(0x00c00000U, quad + 0x0a68U);
		writel_relaxed(0x00c00000U, quad + 0x0a6cU);
		writel_relaxed((28U << 8) | 0x00020008U, quad + 0x0a70U);
		writel_relaxed(0x00e00000U, quad + 0x0a74U);
		writel_relaxed(0x00e00000U, quad + 0x0a78U);
		writel_relaxed((28U << 8) | 0x00020009U, quad + 0x0a7cU);
		wmb();

		if (q != 0U)
			iounmap(quad);
	}
}

static void bcm6858_fpm_init(struct bcm6858_xrdp_priv *priv)
{
	struct device_node *mem_np;
	struct reserved_mem *rmem;
	u32 bbh;
	int i;

	if (!priv->fpm)
		return;

	mem_np = of_parse_phandle(priv->dev->of_node, "memory-region", 0);
	if (!mem_np)
		return;
	rmem = of_reserved_mem_lookup(mem_np);
	of_node_put(mem_np);
	if (!rmem || rmem->size < BCM6858_FPM_MIN_POOL_SIZE ||
	    !IS_ALIGNED(rmem->base, SZ_2M))
		return;

	priv->fpm_pool = devm_memremap(priv->dev, rmem->base, rmem->size,
				       MEMREMAP_WC);
	if (IS_ERR(priv->fpm_pool)) {
		priv->fpm_pool = NULL;
		return;
	}

	/*
	 * Verified from rdpa.ko _data_path_init:
	 *   1. Clear POOL1_EN (safe across soft rebind) & write XON/XOFF.
	 *   2. Assert INIT_MEM alone and poll until hardware clears it to 0.
	 *   3. Enable POOL1_EN (BIT 16) and verify FPM_STAT2 reports >0 tokens.
	 */
	writel_relaxed(0U, priv->fpm + BCM6858_FPM_CTL);
	writel_relaxed(0U, priv->fpm + BCM6858_FPM_INTR_MSK);
	writel_relaxed(0xffffffffU, priv->fpm + BCM6858_FPM_INTR_STS);
	writel_relaxed(0x21b81f81U, priv->fpm + BCM6858_FPM_XON_XOFF);
	writel_relaxed(BCM6858_FPM_CTL_INIT_MEM, priv->fpm + BCM6858_FPM_CTL);
	wmb();

	for (i = 0; i < 65536; i++) {
		if (!(readl_relaxed(priv->fpm + BCM6858_FPM_CTL) &
		      BCM6858_FPM_CTL_INIT_MEM))
			break;
		if ((i & 0xfff) == 0)
			bcm6858_wdt_gpio_kick();
		if (i >= 1024)
			udelay(1);
		else
			cpu_relax();
	}
	if (i == 65536) {
		dev_warn(priv->dev,
			 "FPM INIT_MEM timeout (ctl=0x%08x); falling back to SBPM SRAM TX\n",
			 readl_relaxed(priv->fpm + BCM6858_FPM_CTL));
		devm_memunmap(priv->dev, priv->fpm_pool);
		priv->fpm_pool = NULL;
		return;
	}

	writel_relaxed(BCM6858_FPM_CTL_POOL1_EN, priv->fpm + BCM6858_FPM_CTL);
	wmb();

	if ((readl_relaxed(priv->fpm + BCM6858_FPM_STAT2) & 0x3ffffU) == 0U) {
		dev_warn(priv->dev,
			 "FPM pool reports 0 tokens after INIT_MEM (stat2=0x%08x); falling back to SBPM\n",
			 readl_relaxed(priv->fpm + BCM6858_FPM_STAT2));
		devm_memunmap(priv->dev, priv->fpm_pool);
		priv->fpm_pool = NULL;
		return;
	}

	/* Program DDR pool base in all 8 LAN BBH_TX instances + WAN BBH_TX */
	for (bbh = 0; bbh < BCM6858_MAX_LPORT_PORTS; bbh++) {
		void __iomem *tx = bcm6858_bbh_tx(priv, bbh);

		writel_relaxed(lower_32_bits(rmem->base),
			       tx + BCM6858_BBH_TX_DDRTMBASEL0);
		writel_relaxed(lower_32_bits(rmem->base),
			       tx + BCM6858_BBH_TX_DDRTMBASEL1);
		writel_relaxed(upper_32_bits(rmem->base),
			       tx + BCM6858_BBH_TX_DDRTMBASEH0);
		writel_relaxed(upper_32_bits(rmem->base),
			       tx + BCM6858_BBH_TX_DDRTMBASEH1);
	}
	if (priv->wan_bbh) {
		writel_relaxed(lower_32_bits(rmem->base),
			       priv->wan_bbh + BCM6858_BBH_TX_DDRTMBASEL0);
		writel_relaxed(lower_32_bits(rmem->base),
			       priv->wan_bbh + BCM6858_BBH_TX_DDRTMBASEL1);
		writel_relaxed(upper_32_bits(rmem->base),
			       priv->wan_bbh + BCM6858_BBH_TX_DDRTMBASEH0);
		writel_relaxed(upper_32_bits(rmem->base),
			       priv->wan_bbh + BCM6858_BBH_TX_DDRTMBASEH1);
	}
	wmb();

	priv->fpm_phys = rmem->base;
	priv->fpm_size = rmem->size;
	priv->fpm_tx_ready = true;

	/* Enforce BCM_FPM_COHERENCY_EXCLUDE (Win1 cache=0) on UBUS4 XRDP masters & RNR Quads 0..3 */
	bcm6858_pmc_ubus4_set_fpm_exclude(priv->fpm_phys, priv->fpm_size);
	bcm6858_rnr_quads_init(priv);
	writel_relaxed(0x00200000U | (u32)(priv->fpm_phys >> 20),
		       priv->rnr_regs0 + 0x0040U);
	wmb();

	dev_info(priv->dev, "FPM DDR pool ready (phys=%pa, size=%zu MiB)\n",
		 &priv->fpm_phys, priv->fpm_size >> 20);
}

static void bcm6858_xrdp_hw_init(struct bcm6858_xrdp_priv *priv)
{
	void __iomem *disp = priv->xrdp + BCM6858_XRDP_DSPTCHR;
	void __iomem *uslv = bcm6858_ubus_slv(priv);
	void __iomem *dma0 = priv->xrdp + BCM6858_XRDP_DMA(0);
	void __iomem *dma1 = priv->xrdp + BCM6858_XRDP_DMA(1);
	void __iomem *sdma0 = priv->xrdp + BCM6858_XRDP_DMA(2);
	void __iomem *sdma1 = priv->xrdp + BCM6858_XRDP_DMA(3);
	u32 i, q;

	/* UBUS_MSTR0/1 (0x82d28000 / 0x82d29000) */
	writel_relaxed(0x00020002U, priv->xrdp + BCM6858_XRDP_UBUS_MSTR0 +
		       BCM6858_UBUS_MSTR_HYST_CTRL);
	writel_relaxed(1U, priv->xrdp + BCM6858_XRDP_UBUS_MSTR0 +
		       BCM6858_UBUS_MSTR_EN);
	writel_relaxed(0x00020002U, priv->xrdp + BCM6858_XRDP_UBUS_MSTR1 +
		       BCM6858_UBUS_MSTR_HYST_CTRL);
	writel_relaxed(1U, priv->xrdp + BCM6858_XRDP_UBUS_MSTR1 +
		       BCM6858_UBUS_MSTR_EN);

	/* UBUS_SLV (0x82d2a000): VPB/APB/DQM decode windows & mask IRQs */
	writel_relaxed(0x82d00000U, uslv + BCM6858_UBUS_SLV_VPB_BASE);
	writel_relaxed(0xffe00000U, uslv + BCM6858_UBUS_SLV_VPB_MASK);
	writel_relaxed(0x82e00000U, uslv + BCM6858_UBUS_SLV_APB_BASE);
	writel_relaxed(0xffe00000U, uslv + BCM6858_UBUS_SLV_APB_MASK);
	writel_relaxed(0x82100000U, uslv + BCM6858_UBUS_SLV_DQM_BASE);
	writel_relaxed(0xfff00000U, uslv + BCM6858_UBUS_SLV_DQM_MASK);
	writel_relaxed(0U, uslv + BCM6858_UBUS_SLV_IER);
	writel_relaxed(0xffffffffU, uslv + BCM6858_UBUS_SLV_ISR);

	/*
	 * QM internal UBUS_SLV (0x82140000): unlock QM APB (0x82100000),
	 * QM VPB (0x82140000) & DQM (0x82180000) decode windows so QM
	 * registers return real hardware state instead of 0xdeadbeaf.
	 */
	{
		void __iomem *qm_uslv = ioremap(0x82140000UL, 0x100U);

		if (qm_uslv) {
			writel_relaxed(0x82140000U, qm_uslv + 0x04U);
			writel_relaxed(0x000c0000U, qm_uslv + 0x08U);
			writel_relaxed(0x82100000U, qm_uslv + 0x0cU);
			writel_relaxed(0x000c0000U, qm_uslv + 0x10U);
			writel_relaxed(0x82180000U, qm_uslv + 0x14U);
			writel_relaxed(0x000c0000U, qm_uslv + 0x18U);
			wmb();
			iounmap(qm_uslv);
		}
	}

	/* SBPM (0x82d2c000): 4092 BNs in 512 KiB PSRAM */
	bcm6858_sbpm_init(priv);

	/* Soft-reset DMA0/1 & SDMA0/1 internal pointers */
	for (i = 0; i < 4U; i++)
		writel_relaxed(0x0000ffffU, priv->xrdp + BCM6858_XRDP_DMA(i) + 0x0d0U);
	wmb();
	udelay(10);
	for (i = 0; i < 4U; i++)
		writel_relaxed(0U, priv->xrdp + BCM6858_XRDP_DMA(i) + 0x0d0U);

	writel_relaxed(0x10U, dma0 + 0x0d4U);
	writel_relaxed(0x10U, dma1 + 0x0d4U);
	writel_relaxed(0x08U, sdma0 + 0x0d4U);
	writel_relaxed(0x08U, sdma1 + 0x0d4U);

	/* DMA0/SDMA0 slot 4: PON WAN (BB_ID RX 45 / TX 46; g_dma_to_bbh_x[0][4]=8) */
	for (i = 0; i < 6U; i++) {
		writel_relaxed(0U, dma0 + 0x004U + 4U * i);
		writel_relaxed(0U, dma0 + 0x024U + 4U * i);
		writel_relaxed(0U, sdma0 + 0x004U + 4U * i);
		writel_relaxed(0U, sdma0 + 0x024U + 4U * i);
	}
	writel_relaxed(0U, dma0 + 0x004U + 4U * 4U);
	writel_relaxed(30U, dma0 + 0x024U + 4U * 4U);
	writel_relaxed((6U << 8) | 8U, dma0 + 0x044U + 4U * 4U);
	writel_relaxed(0x84U, dma0 + 0x064U + 4U * 4U);
	writel_relaxed(((u32)BCM6858_BB_ID_TX_PON_ETH_PD << 8),
		       dma0 + 0x084U + 4U * 4U);
	writel_relaxed(0x0101U, dma0 + 0x0a4U + 4U * 4U);

	writel_relaxed(32U, sdma0 + 0x004U + 4U * 4U);
	writel_relaxed(30U, sdma0 + 0x024U + 4U * 4U);
	writel_relaxed((6U << 8) | 8U, sdma0 + 0x044U + 4U * 4U);
	writel_relaxed(0x84U, sdma0 + 0x064U + 4U * 4U);
	writel_relaxed(((u32)BCM6858_BB_ID_TX_PON_ETH_PD << 8) |
		       BCM6858_BB_ID_RX_PON, sdma0 + 0x084U + 4U * 4U);
	writel_relaxed(0x0101U, sdma0 + 0x0a4U + 4U * 4U);

	/* DMA1/SDMA1 slots 0..3: active LAN ports (eth0..eth3) */
	for (i = 0; i < ARRAY_SIZE(bcm6858_lan_hw); i++) {
		const struct bcm6858_lan_hw_cfg *hw = &bcm6858_lan_hw[i];
		u32 s = hw->dma_slot;
		u32 periph = ((u32)hw->tx_bb_id << 8) | hw->rx_bb_id;

		writel_relaxed(0U, dma1 + 0x004U + 4U * s);
		writel_relaxed(hw->dma_rd, dma1 + 0x024U + 4U * s);
		writel_relaxed(hw->dma_uth, dma1 + 0x044U + 4U * s);
		writel_relaxed(0x84U, dma1 + 0x064U + 4U * s);
		writel_relaxed(periph, dma1 + 0x084U + 4U * s);
		writel_relaxed(0U, dma1 + 0x0a4U + 4U * s);

		writel_relaxed(hw->dma_wr, sdma1 + 0x004U + 4U * s);
		writel_relaxed(hw->dma_rd, sdma1 + 0x024U + 4U * s);
		writel_relaxed(hw->dma_uth, sdma1 + 0x044U + 4U * s);
		writel_relaxed(0x84U, sdma1 + 0x064U + 4U * s);
		writel_relaxed(periph, sdma1 + 0x084U + 4U * s);
		writel_relaxed(0U, sdma1 + 0x0a4U + 4U * s);
	}

	/* XLIF[0..7] (0x82d2b000 + 0x200*p): enable RX/TX interfaces & threshold */
	for (i = 0; i < BCM6858_MAX_LPORT_PORTS; i++) {
		void __iomem *xlif = priv->xrdp + BCM6858_XRDP_XLIF(i);

		writel_relaxed(0U, xlif + BCM6858_XLIF_RX_IF_DIS);
		writel_relaxed(0U, xlif + BCM6858_XLIF_TX_IF_ENABLE);
		writel_relaxed(0U, xlif + BCM6858_XLIF_URUN_PORT_EN);
		writel_relaxed(0x0cU, xlif + BCM6858_XLIF_TX_THRESHOLD);
	}

	/* Configure active LAN BBH_RX/TX using exact silicon-verified values */
	for (i = 0; i < ARRAY_SIZE(bcm6858_lan_hw); i++) {
		const struct bcm6858_lan_hw_cfg *hw = &bcm6858_lan_hw[i];
		void __iomem *rx = bcm6858_bbh_rx(priv, hw->bbh);
		void __iomem *tx = bcm6858_bbh_tx(priv, hw->bbh);

		writel_relaxed(0U, rx + BCM6858_BBH_RX_ENABLE);
		writel_relaxed(0x000000ffU, rx + BCM6858_BBH_RX_RXRSTRST);
		writel_relaxed(0x00007fffU, tx + BCM6858_BBH_TX_TXRSTCMD);
		wmb();
		udelay(10);
		writel_relaxed(0U, rx + BCM6858_BBH_RX_RXRSTRST);
		writel_relaxed(0U, tx + BCM6858_BBH_TX_TXRSTCMD);

		/* BBH_TX[bbh]: LAN Ethernet, DMA1/SDMA1/SBPM/FPM, rnr0=Core 0, rnr1=Core 1 */
		writel_relaxed(0U, tx + BCM6858_BBH_TX_MACTYPE);
		writel_relaxed(((u32)BCM6858_BB_ID_FPM << 24) |
			       ((u32)BCM6858_BB_ID_SBPM << 16) |
			       ((u32)BCM6858_BB_ID_SDMA1 << 8) |
			       BCM6858_BB_ID_DMA1,
			       tx + BCM6858_BBH_TX_BBCFG_1);
		writel_relaxed((1U << 8) | 0U, tx + BCM6858_BBH_TX_BBCFG_2);
		writel_relaxed(0x20200001U, tx + BCM6858_BBH_TX_DDR_CFG);
		writel_relaxed(BCM6858_BBH_TX_RNRCFG1_SCRATCH,
			       tx + BCM6858_BBH_TX_RNRCFG_1(0));
		writel_relaxed(BCM6858_C1_RNRCFG1_SCRATCH,
			       tx + BCM6858_BBH_TX_RNRCFG_1(1));
		writel_relaxed((0x0fU << 16) | (BCM6858_BBH_TX_SEQ_QWORD + hw->lport),
			       tx + BCM6858_BBH_TX_RNRCFG_2(0));
		writel_relaxed((0x0fU << 16) | (BCM6858_C1_LAN_SEQ_QWORD + hw->lport),
			       tx + BCM6858_BBH_TX_RNRCFG_2(1));
		writel_relaxed(hw->tx_dmacfg, tx + BCM6858_BBH_TX_DMACFG);
		writel_relaxed(hw->tx_dmacfg, tx + BCM6858_BBH_TX_SDMACFG);
		/*
		 * Preserve BBH_TX_SBPMCFG reset default (0x00000c02):
		 * bits [12:8] = 0x0c (12 max OTF SBPM GET_NEXT requests).
		 * Zeroing it deadlocks every SBPM TX frame with nblk >= 3!
		 */
		writel_relaxed(0x00000c02U, tx + BCM6858_BBH_TX_SBPMCFG);
		writel_relaxed(hw->tx_dfifo, tx + BCM6858_BBH_TX_DFIFOCTRL);
		writel_relaxed(0U, tx + BCM6858_BBH_TX_ARB_CFG);
		writel_relaxed(0U, tx + 0x044U);
		writel_relaxed(0U, tx + BCM6858_BBH_TX_Q2RNR);
		writel_relaxed(0U, tx + 0x04cU);
		writel_relaxed(0U, tx + 0x0b8U);
		writel_relaxed(0x00090000U, tx + BCM6858_BBH_TX_LAN_PDBASE);
		writel_relaxed(0x00080008U, tx + BCM6858_BBH_TX_LAN_PDSIZE);
		writel_relaxed(0U, tx + 0x500U);
		writel_relaxed(0U, tx + 0x550U);
		writel_relaxed(0U, tx + 0x600U);
		writel_relaxed(1U, tx + BCM6858_BBH_TX_LAN_PDEMPTY);
		writel_relaxed(hw->tx_thresh, tx + BCM6858_BBH_TX_LAN_TXTHRESH);
		writel_relaxed(1U, tx + 0x60cU);
		writel_relaxed(1U, tx + 0x610U);

		/* BBH_RX[bbh]: route into DSPTCHR normal VIQ = lport, excl VIQ = bbh */
		writel_relaxed(((u32)BCM6858_BB_ID_SBPM << 16) |
			       ((u32)BCM6858_BB_ID_DISPATCHER << 8) |
			       BCM6858_BB_ID_SDMA1,
			       rx + BCM6858_BBH_RX_BBCFG);
		writel_relaxed(((u32)hw->bbh << 8) | hw->lport,
			       rx + BCM6858_BBH_RX_DISPVIQ);
		writel_relaxed(0U, rx + 0x008U);
		writel_relaxed(0U, rx + 0x00cU);
		writel_relaxed(0U, rx + 0x010U);
		writel_relaxed(0U, rx + 0x014U);
		writel_relaxed(0U, rx + 0x018U);
		writel_relaxed(hw->sdma_addr, rx + BCM6858_BBH_RX_SDMAADDR);
		writel_relaxed(hw->sdma_cfg, rx + BCM6858_BBH_RX_SDMACFG);
		writel_relaxed(0x40404040U, rx + BCM6858_BBH_RX_MINPKT0);
		writel_relaxed(0x06000600U, rx + BCM6858_BBH_RX_MAXPKT0);
		writel_relaxed(0x06000600U, rx + BCM6858_BBH_RX_MAXPKT1);
		writel_relaxed(BCM6858_BBH_RX_HDR_OFF,
			       rx + BCM6858_BBH_RX_SOPOFFSET);
		writel_relaxed(0U, rx + BCM6858_BBH_RX_FLOWCTRL);
		writel_relaxed(0U, rx + BCM6858_BBH_RX_CRCOMITDIS);
		writel_relaxed(0U, rx + 0x040U);
		writel_relaxed(0xffU, rx + 0x044U);
		writel_relaxed(0U, rx + 0x048U);
		writel_relaxed(0U, rx + 0x050U);
		writel_relaxed(0U, rx + 0x054U);
		writel_relaxed(0U, rx + 0x058U);
		writel_relaxed(0U, rx + 0x05cU);
		writel_relaxed(0U, rx + BCM6858_BBH_RX_MACMODE);
		writel_relaxed(0x0fU, rx + BCM6858_BBH_RX_SBPMCFG);
		writel_relaxed(0U, rx + 0x074U);
		writel_relaxed(0U, rx + 0x078U);
	}

	/*
	 * Pre-reset & configure BBH_RX_WAN (0x80172000) BEFORE DSPTCHR starts
	 * so DSPTCHR delivers the initial 16 VIQ 8 credits to BBH_RX_WAN.
	 * Keep ENABLE=0 until bcm6858_do_pon_configure() arms the PON MAC, and
	 * NEVER pulse RXRSTRST after DSPTCHR starts (it wipes CREDITCNT -> 0
	 * causing permanent DISPCONG drops!).
	 */
	if (priv->wan_bbh) {
		void __iomem *rxw = priv->wan_bbh + 0x2000U;

		writel_relaxed(0U, rxw + BCM6858_BBH_RX_ENABLE);
		writel_relaxed(0x000000ffU, rxw + BCM6858_BBH_RX_RXRSTRST);
		wmb();
		udelay(10);
		writel_relaxed(0U, rxw + BCM6858_BBH_RX_RXRSTRST);
		writel_relaxed(((u32)BCM6858_BB_ID_SBPM << 16) |
			       ((u32)BCM6858_BB_ID_DISPATCHER << 8) |
			       BCM6858_BB_ID_SDMA0,
			       rxw + BCM6858_BBH_RX_BBCFG);
		writel_relaxed((BCM6858_WAN_BBH_ID << 8) | BCM6858_WAN_BBH_ID,
			       rxw + BCM6858_BBH_RX_DISPVIQ);
		writel_relaxed(0U, rxw + 0x008U);
		writel_relaxed(0U, rxw + 0x00cU);
		writel_relaxed(0U, rxw + 0x010U);
		writel_relaxed(0U, rxw + 0x014U);
		writel_relaxed(0U, rxw + 0x018U);
		writel_relaxed(0x0000U, rxw + BCM6858_BBH_RX_SDMAADDR);
		writel_relaxed(0x2020U, rxw + BCM6858_BBH_RX_SDMACFG);
		writel_relaxed(0x40404040U, rxw + BCM6858_BBH_RX_MINPKT0);
		writel_relaxed(((u32)BCM6858_PON_MAX_MTU << 16) |
			       BCM6858_PON_MAX_MTU,
			       rxw + BCM6858_BBH_RX_MAXPKT0);
		writel_relaxed(((u32)BCM6858_PON_MAX_MTU << 16) |
			       BCM6858_PON_MAX_MTU,
			       rxw + BCM6858_BBH_RX_MAXPKT1);
		writel_relaxed(BCM6858_BBH_RX_HDR_OFF,
			       rxw + BCM6858_BBH_RX_SOPOFFSET);
		writel_relaxed(0U, rxw + BCM6858_BBH_RX_FLOWCTRL);
		writel_relaxed(0U, rxw + BCM6858_BBH_RX_CRCOMITDIS);
		writel_relaxed(0U, rxw + 0x040U);
		writel_relaxed(0xffU, rxw + 0x044U);
		writel_relaxed(0U, rxw + 0x048U);
		writel_relaxed(0U, rxw + 0x050U);
		writel_relaxed(0U, rxw + 0x054U);
		writel_relaxed(0U, rxw + 0x058U);
		writel_relaxed(0U, rxw + 0x05cU);
		writel_relaxed(0U, rxw + BCM6858_BBH_RX_MACMODE);
		writel_relaxed(0x0fU, rxw + BCM6858_BBH_RX_SBPMCFG);
		writel_relaxed(0U, rxw + 0x074U);
		writel_relaxed(0U, rxw + 0x078U);
	}

	/* DSPTCHR (0x82d20000): full VIQ/BDRAM/RG0/task-mask bringup */
	writel_relaxed(0U, disp + BCM6858_DSPTCHR_REORDR_CFG);
	writel_relaxed(0U, disp + BCM6858_DSPTCHR_VQ_EN);
	wmb();

	for (q = 0; q < 32U; q++) {
		writel_relaxed(0xff3ff3ffU, disp + 0x0080U + 4U * q);
		writel_relaxed(0xff3ff3ffU, disp + 0x0100U + 4U * q);
		writel_relaxed(0U, disp + BCM6858_DSPTCHR_Q_LIMITS(q));
		writel_relaxed(0U, disp + BCM6858_DSPTCHR_Q_COHRENCY(q));
		writel_relaxed(0U, disp + BCM6858_DSPTCHR_QDES_HEAD(q));
		writel_relaxed(0U, disp + BCM6858_DSPTCHR_QDES_HEAD(q) + 0x0cU);
	}
	writel_relaxed(0xff3ff3ffU, disp + 0x0180U);
	writel_relaxed(0x0a1c2162U, disp + 0x0184U);
	/*
	 * Bound total DSPTCHR packet buffering to 160 packets (80 guaranteed =
	 * 5 active VIQs x 16 + 80 common) and per-VIQ max_q_size = 96 packets.
	 * With 64 Host RX / Core 3 ingress ring entries and 5 x 16 = 80 BBH_RX
	 * pre-fetched SBNs, worst-case SBPM usage stays <= 2,768 BNs @ 1518B
	 * (<= 3,664 @ 2048B), strictly below UG0_TRSH (4,000 / 4,092 BNs).
	 */
	writel_relaxed(80U, disp + 0x04d0U);
	writel_relaxed(80U, disp + 0x04d4U);
	writel_relaxed(80U, disp + 0x04d8U);
	writel_relaxed(80U, disp + 0x04dcU);

	/* 1024-entry singly-linked BDRAM free list (+0x3000) */
	for (i = 0; i < BCM6858_DSPTCHR_BDRAM_ENTRIES - 1U; i++)
		writel_relaxed((i + 1U) << 2,
			       disp + BCM6858_DSPTCHR_BDRAM_NEXT(i));
	writel_relaxed(0U, disp + BCM6858_DSPTCHR_BDRAM_NEXT(BCM6858_DSPTCHR_BDRAM_ENTRIES - 1U));

	/* Carve 1 BDRAM node each for VIQs 0..8; free list starts at 9 */
	for (q = 0; q <= BCM6858_WAN_BBH_ID; q++) {
		writel_relaxed(q, disp + BCM6858_DSPTCHR_QDES_HEAD(q));
		writel_relaxed(q, disp + BCM6858_DSPTCHR_QDES_HEAD(q) + 0x0cU);
	}
	writel_relaxed(9U, disp + BCM6858_DSPTCHR_FLLDES_HEAD);
	writel_relaxed(9U, disp + 0x2704U);
	writel_relaxed(0x400U, disp + 0x2708U);
	writel_relaxed(BCM6858_DSPTCHR_BDRAM_ENTRIES - 1U,
		       disp + BCM6858_DSPTCHR_FLLDES_TAIL);
	writel_relaxed(0x400U, disp + 0x2714U);

	/* Active LAN VIQs (0, 1, 2, 4) -> BB_ID_RX_BBH_{4,1,2,0} */
	for (i = 0; i < ARRAY_SIZE(bcm6858_lan_hw); i++) {
		const struct bcm6858_lan_hw_cfg *hw = &bcm6858_lan_hw[i];
		u32 viq = hw->lport;

		writel_relaxed((16U << 10) | 96U, disp + BCM6858_DSPTCHR_Q_LIMITS(viq));
		writel_relaxed(0x00000400U, disp + BCM6858_DSPTCHR_Q_COHRENCY(viq));
		writel_relaxed(0x00020000U | hw->rx_bb_id,
			       disp + BCM6858_DSPTCHR_CRDT_CFG(viq));
	}
	/* WAN VIQ 8 -> BB_ID_RX_PON (45) */
	writel_relaxed((16U << 10) | 96U,
		       disp + BCM6858_DSPTCHR_Q_LIMITS(BCM6858_WAN_BBH_ID));
	writel_relaxed(0x00000400U,
		       disp + BCM6858_DSPTCHR_Q_COHRENCY(BCM6858_WAN_BBH_ID));
	writel_relaxed(0x00020000U | BCM6858_BB_ID_RX_PON,
		       disp + BCM6858_DSPTCHR_CRDT_CFG(BCM6858_WAN_BBH_ID));

	/* Route VIQs to Runner Core 0 Thread 0 (PD @ 0x0140/8 = 0x28) */
	writel_relaxed(0U, disp + BCM6858_DSPTCHR_Q_DEST);
	writel_relaxed(0x0140U >> 3, disp + 0x0480U);
	for (i = 0; i < 64U; i++)
		writel_relaxed(0U, disp + 0x0500U + 4U * i);
	writel_relaxed(BIT(0), disp + 0x0500U);
	for (i = 0; i < 8U; i++)
		writel_relaxed(0U, disp + BCM6858_DSPTCHR_MASK_MSK_Q(i));
	writel_relaxed(0x00000117U, disp + BCM6858_DSPTCHR_MASK_MSK_Q(0));
	writel_relaxed(0x00000117U, disp + 0x0620U);
	writel_relaxed(0U, disp + 0x0624U);
	/*
	 * Seed DSPTCHR egress QM credits so the reorder egress pop FSM drains
	 * completed drop PDs (W2[31]=1) back to FLL/pools without requiring QM
	 * to be powered on. Drop PDs do not decrement QM credit (silicon-verified).
	 */
	writel_relaxed(0x00000010U, disp + BCM6858_DSPTCHR_EGRS_DLY_QM_CRDT);
	writel_relaxed(0x00000010U, disp + BCM6858_DSPTCHR_EGRS_NON_DLY_QM_CRDT);
	for (i = 0; i < 32U; i++)
		writel_relaxed(0U, disp + 0x0900U + 4U * i);
	writel_relaxed(1U, disp + 0x0980U);
	writel_relaxed(0U, disp + 0x0984U);
	writel_relaxed(0x00000201U, disp + 0x0850U);
	writel_relaxed(0x0000001fU, disp + 0x0990U);
	wmb();

	/* Enable LAN VIQs 0, 1, 2, 4 + WAN VIQ 8 (so BBH_RX_WAN gets initial credits) */
	writel_relaxed(0x00000117U, disp + BCM6858_DSPTCHR_VQ_EN);
	writel_relaxed(0x00050101U, disp + BCM6858_DSPTCHR_REORDR_CFG);

	/* Configure ALL 4 Runner Quads (0..3) & Core 0 DMA windows */
	bcm6858_rnr_quads_init(priv);
	writel_relaxed(0x00000001U, priv->rnr_regs0 + 0x004cU);
	writel_relaxed(priv->fpm_tx_ready ?
		       (0x00200000U | (u32)(priv->fpm_phys >> 20)) : 0x002000f0U,
		       priv->rnr_regs0 + 0x0040U);
	writel_relaxed(0x00000826U, priv->rnr_regs0 + BCM6858_RNR_CFG_PSRAM_CFG);
	wmb();
}

/* ------------------------------------------------------------------
 * Pure-Source Runner Core 0 Firmware Loader (0x82200000 / 0x82280000)
 * ------------------------------------------------------------------ */

static void bcm6858_populate_rx_flow_table_locked(struct bcm6858_xrdp_priv *priv)
{
	unsigned int p;

	/*
	 * LAN rx_flow_id always has W2[26]=1 (0x100..0x1ff). Never touch
	 * indices 0x000..0x0ff so PON WAN GEM/LLID flows stay intact!
	 */
	for (p = 0; p < ARRAY_SIZE(bcm6858_lan_hw); p++) {
		const struct bcm6858_lan_hw_cfg *hw = &bcm6858_lan_hw[p];
		u8 val = (u8)(hw->lport << 3);

		writeb_relaxed(val, priv->rnr_mem0 + BCM6858_BBH_RX_FLOW_TABLE +
			       ((0x100U + hw->rx_bb_id) << 1));
		writeb_relaxed(val, priv->rnr_mem0 + BCM6858_BBH_RX_FLOW_TABLE +
			       ((0x100U + hw->lport) << 1));
	}
}

static int bcm6858_load_rnr_words(struct bcm6858_xrdp_priv *priv,
				  const u32 *word_arr, const u8 *raw_be,
				  u32 words, const char *src_name,
				  bool fastpath)
{
	void __iomem *inst = priv->rnr_mem0 + BCM6858_RNR_INST0_OFF;
	void __iomem *cntxt = priv->rnr_mem0 + BCM6858_RNR_CNTXT0_OFF;
	void __iomem *pred = priv->rnr_mem0 + BCM6858_RNR_PRED0_OFF;
	void __iomem *rnr0 = priv->rnr_regs0;
	unsigned long ier_flags;
	u32 i;

	if (!words || words > BCM6858_RNR_INST_WORDS)
		return -EINVAL;

	spin_lock_bh(&priv->hw_lock);
	spin_lock(&priv->tx_lock);

	/* Quiesce LAN BBH_RX & mask UBUS_SLV RX IRQs before halting Core 0 */
	for (i = 0; i < ARRAY_SIZE(bcm6858_lan_hw); i++)
		writel_relaxed(0U,
			       bcm6858_bbh_rx(priv, bcm6858_lan_hw[i].bbh) +
			       BCM6858_BBH_RX_ENABLE);
	spin_lock_irqsave(&priv->ier_lock, ier_flags);
	priv->ier_mask = 0U;
	writel_relaxed(0U, bcm6858_ubus_slv(priv) + BCM6858_UBUS_SLV_IER);
	wmb();
	spin_unlock_irqrestore(&priv->ier_lock, ier_flags);
	writel_relaxed(BCM6858_RX_IRQ_MASK_ALL,
		       bcm6858_ubus_slv(priv) + BCM6858_UBUS_SLV_ISR);
	wmb();

	/* Drain pending Host TX ring entries and wait for Core 0 idle before halting */
	if (priv->fw_loaded && priv->tx_ring_active) {
		u32 wait_us;

		for (wait_us = 0; wait_us < 5000U; wait_us += 10U) {
			bool busy = false;

			for (i = 0; i < BCM6858_BBH_HOST_TX_ENTRIES; i++) {
				if (bcm6858_be32_read(priv->rnr_mem0 +
						      BCM6858_BBH_HOST_TX_RING +
						      (i << 4)) != 0U) {
					busy = true;
					break;
				}
			}
			if (!busy)
				break;
			udelay(10);
		}
		for (wait_us = 0; wait_us < 5000U; wait_us += 10U) {
			if (readl_relaxed(rnr0 + BCM6858_RNR_CFG_PROFILING_STS) &
			    BIT(13))
				break;
			udelay(10);
		}
		udelay(50);
	}

	/* Halt Runner Core 0 before updating IMEM/CNTXT/PRED */
	writel_relaxed(0x01ffe700U, rnr0 + BCM6858_RNR_CFG_GLOBAL_CTRL);
	wmb();
	udelay(50);

	/*
	 * If switching out of an active fastpath firmware, reclaim any trailing
	 * completed SBPM chains still queued in FP_FREE_RING (zero SBPM leaks).
	 */
	if (priv->fw_loaded && priv->rnr_offload_enabled &&
	    bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_FP_INIT_DONE)) {
		u32 p;

		for (p = 0; p < BCM6858_MAX_PORTS; p++) {
			u8 head = readb_relaxed(priv->rnr_mem0 +
						BCM6858_BBH_FP_FREE_HEAD + p);
			u8 tail = readb_relaxed(priv->rnr_mem0 +
						BCM6858_BBH_FP_FREE_TAIL + p);
			u32 n = 0;

			while (head != tail && n < BCM6858_BBH_FP_FREE_SLOTS) {
				u32 off = BCM6858_BBH_FP_FREE_RING + (p << 5) +
					  ((u32)(head & 7U) << 2);
				u32 entry = bcm6858_be32_read(priv->rnr_mem0 + off);
				u16 bn0 = (u16)(entry & BCM6858_SBPM_BN_MASK);

				if (bn0 < BCM6858_SBPM_MAX_BNS)
					bcm6858_sbpm_free(priv, bn0);
				head++;
				n++;
			}
		}
	}

	/* Quad 0 PSRAM DMA base = 0x826 + quad (0 -> 0x826) */
	writel_relaxed(0x00000001U, rnr0 + 0x004cU);
	writel_relaxed(priv->fpm_tx_ready ?
		       (0x00200000U | (u32)(priv->fpm_phys >> 20)) : 0x002000f0U,
		       rnr0 + 0x0040U);
	writel_relaxed(0x00000826U, rnr0 + BCM6858_RNR_CFG_PSRAM_CFG);

	for (i = 0; i < words; i++) {
		u32 insn = word_arr ? word_arr[i] :
				      get_unaligned_be32(raw_be + i * 4U);

		bcm6858_be32_write(insn, inst + i * 4U);
	}
	for (; i < BCM6858_RNR_INST_WORDS; i++)
		bcm6858_be32_write(BCM6858_RNR_NOP, inst + i * 4U);

	/*
	 * Populate all 512 words of RNR_PRED (0x8221c000..0x8221c7fc):
	 * hardware IMEM odd-parity for all non-branch opcodes ((insn >> 28) >= 2,
	 * i.e. (insn & 0xe0000000U) != 0), 0 for branch opcodes (verified 100%
	 * across all 40,960 stock rdpa.ko instructions and CFE Core 0).
	 */
	for (i = 0; i < BCM6858_RNR_PRED_WORDS; i++) {
		u16 pred16 = 0;
		u32 b;

		for (b = 0; b < 16U; b++) {
			u32 pc = i * 16U + b;
			u32 insn = BCM6858_RNR_NOP;

			if (pc < words)
				insn = word_arr ? word_arr[pc] :
				       get_unaligned_be32(raw_be + pc * 4U);
			if ((insn & 0xe0000000U) && (hweight32(insn) & 1U))
				pred16 |= (u16)BIT(b);
		}
		bcm6858_be32_write((u32)pred16, pred + i * 4U);
	}

	for (i = 0; i < BCM6858_RNR_CNTXT_THREADS * BCM6858_RNR_CNTXT_STRIDE;
	     i += 4U)
		writel_relaxed(0U, cntxt + i);

	/* Park Threads 2..15 at vec_idle (0x005c) so BBH_TX Thr-15 wakeups sleep safely */
	for (i = 2U; i < BCM6858_RNR_CNTXT_THREADS; i++)
		bcm6858_be32_write(BCM6858_RNR_IDLE_PC << 16,
				   priv->rnr_mem0 + BCM6858_RNR_CNTXT_REG(i, 16));

	/* Thread 0 (RX) & Thread 1 (TX) initial context matching GEN4 ABI */
	bcm6858_be32_write(0x04000000U,
			   priv->rnr_mem0 + BCM6858_RNR_CNTXT_REG(0, 9));
	bcm6858_be32_write(BCM6858_BB_ID_DISPATCHER,
			   priv->rnr_mem0 + BCM6858_RNR_CNTXT_REG(0, 10));
	bcm6858_be32_write((0x0154U << 16) | 0x0140U,
			   priv->rnr_mem0 + BCM6858_RNR_CNTXT_REG(0, 16));
	bcm6858_be32_write(BCM6858_BBH_RX_RING,
			   priv->rnr_mem0 + BCM6858_RNR_CNTXT_REG(0, 17));

	bcm6858_be32_write(BCM6858_BBH_TX_HDR,
			   priv->rnr_mem0 + BCM6858_RNR_CNTXT_REG(1, 8));
	bcm6858_be32_write(BCM6858_BBH_TX_EGRESS,
			   priv->rnr_mem0 + BCM6858_RNR_CNTXT_REG(1, 9));
	bcm6858_be32_write(0x0308U << 16,
			   priv->rnr_mem0 + BCM6858_RNR_CNTXT_REG(1, 16));

	/* Flush pending RX ring SBPM chains & zero Host RX / TX rings */
	for (i = 0; i < BCM6858_BBH_RX_RING_ENTRIES; i++) {
		void __iomem *e = priv->rnr_mem0 + BCM6858_BBH_RX_RING + i * 16U;
		u32 w1 = bcm6858_be32_read(e + 0x04U);

		if (priv->fw_loaded && w1) {
			u32 w0 = bcm6858_be32_read(e + 0x00U);
			u16 bn0 = (u16)((w0 >> 14) & BCM6858_SBPM_BN_MASK);

			if (bn0 < BCM6858_SBPM_MAX_BNS)
				bcm6858_sbpm_free(priv, bn0);
		}
		writel_relaxed(0U, e + 0x00U);
		writel_relaxed(0U, e + 0x04U);
		writel_relaxed(0U, e + 0x08U);
		writel_relaxed(0U, e + 0x0cU);
	}
	for (i = 0; i < BCM6858_BBH_HOST_TX_ENTRIES; i++) {
		void __iomem *e = priv->rnr_mem0 + BCM6858_BBH_HOST_TX_RING + i * 16U;
		u32 w1 = bcm6858_be32_read(e + 0x00U);

		if (priv->tx_ring_active && w1) {
			u32 w3 = bcm6858_be32_read(e + 0x0cU);

			if (w3 & BIT(30)) {
				u16 bn0 = (u16)(w3 & BCM6858_SBPM_BN_MASK);

				if (bn0 < BCM6858_SBPM_MAX_BNS)
					bcm6858_sbpm_free(priv, bn0);
			} else if (priv->fpm_tx_ready && priv->fpm) {
				u32 len = w1 & 0x3fffU;

				bcm6858_fpm_free_token(priv, w3 & 0x1ffffU,
						       len ? len : 64U);
			}
		}
		writel_relaxed(0U, e + 0x00U);
		writel_relaxed(0U, e + 0x04U);
		writel_relaxed(0U, e + 0x08U);
		writel_relaxed(0U, e + 0x0cU);
	}

	/* Populate LAN RX_FLOW_TABLE (0x0400) and sync TX seq counters */
	bcm6858_populate_rx_flow_table_locked(priv);
	for (i = 0; i < BCM6858_MAX_PORTS; i++) {
		bool c1 = priv->tx_core1_active && priv->tx_c1_mem;
		u8 hw = (i == BCM6858_PORT_PON) ?
			(priv->pon_configured ?
			 readb_relaxed((c1 ? priv->tx_c1_mem + BCM6858_C1_WAN_SEQ :
					     priv->rnr_mem0 + BCM6858_BBH_WAN_TX_SEQ) +
				       priv->pon_def_tcont) : 0U) :
			readb_relaxed((c1 ? priv->tx_c1_mem + BCM6858_C1_LAN_SEQ :
					    priv->rnr_mem0 + BCM6858_BBH_TX_SEQ) + i * 8U);

		priv->tx_seq[i] = hw;
		if (!c1) {
			writeb_relaxed(hw, priv->rnr_mem0 + BCM6858_BBH_HOST_TX_CNT + i);
			writeb_relaxed(0U, priv->rnr_mem0 + BCM6858_BBH_FP_TX_CNT + i);
		}
	}
	if (priv->pon_configured) {
		for (i = 0; i < BCM6858_PON_MAX_TCONTS; i++) {
			u8 hw = readb_relaxed(priv->rnr_mem0 +
					      BCM6858_BBH_WAN_TX_SEQ + i);

			writeb_relaxed(hw, priv->rnr_mem0 +
				       BCM6858_BBH_WAN_HOST_TX_CNT + i);
			writeb_relaxed(0U, priv->rnr_mem0 +
				       BCM6858_BBH_WAN_FP_TX_CNT + i);
		}
	}

	/* Re-populate SMAC & ENCAP tables */
	for (i = 0; i < BCM6858_BBH_SMAC_SLOTS; i++) {
		if (priv->smac_valid_mask & BIT(i)) {
			const u8 *mac = priv->smac_tbl[i];
			void __iomem *dst = priv->rnr_mem0 +
					    BCM6858_BBH_PORT_SMAC_TBL + i * 8U;

			bcm6858_be32_write(((u32)mac[0] << 24) |
					   ((u32)mac[1] << 16) |
					   ((u32)mac[2] << 8) | mac[3], dst);
			bcm6858_be32_write(((u32)mac[4] << 24) |
					   ((u32)mac[5] << 16), dst + 4U);
		}
	}
	for (i = 0; i < BCM6858_BBH_ENCAP_SLOTS; i++) {
		if (priv->encap_valid_mask & BIT(i))
			bcm6858_be32_write(priv->encap_tbl[i],
					   priv->rnr_mem0 +
					   BCM6858_BBH_ENCAP_TBL + i * 4U);
	}

	/* Keep Core 0 FP_TXQ_TAIL / FP_C1_DB_SEQ synced with Core 1 */
	if (priv->tx_core1_active && priv->tx_c1_mem) {
		for (i = 0; i < 8U; i += 4U) {
			u32 h = readl_relaxed(priv->tx_c1_mem + 0x0100U + i);

			writel_relaxed(h, priv->rnr_mem0 + 0x1110U + i);
			writel_relaxed(h, priv->rnr_mem0 + 0x1118U + i);
		}
		bcm6858_be32_write(bcm6858_be32_read(priv->tx_c1_mem + 0x0130U),
				   priv->rnr_mem0 + BCM6858_BBH_FP_C1_DB_SEQ);
		if (priv->ipc_ddr_va) {
			for (i = 0; i < 8U; i += 4U)
				put_unaligned_le32(readl_relaxed(priv->tx_c1_mem + 0x0100U + i),
						   (u8 *)priv->ipc_ddr_va + 0x8fc0U + i);
			put_unaligned_be32(bcm6858_be32_read(priv->tx_c1_mem + 0x0130U),
					   (u8 *)priv->ipc_ddr_va + 0x8fc8U);
			dma_wmb();
		}
	} else {
		for (i = 0x1110U; i < 0x1120U; i += 4U)
			writel_relaxed(0U, priv->rnr_mem0 + i);
		bcm6858_be32_write(0U, priv->rnr_mem0 + BCM6858_BBH_FP_C1_DB_SEQ);
	}
	bcm6858_be32_write((u32)priv->ipc_ddr_pa,
			   priv->rnr_mem0 + BCM6858_BBH_FP_IPC_DDR_PA);

	bcm6858_be32_write(1U, priv->rnr_mem0 + BCM6858_BBH_RX_IRQ_ITR_VAL);
	bcm6858_be32_write(2U, priv->rnr_mem0 + BCM6858_BBH_RX_IRQ1_ITR_VAL);
	bcm6858_be32_write(4U, priv->rnr_mem0 + BCM6858_BBH_RX_IRQ2_ITR_VAL);
	bcm6858_be32_write(8U, priv->rnr_mem0 + BCM6858_BBH_RX_IRQ3_ITR_VAL);
	bcm6858_be32_write(priv->fp_dispatch_mask,
			   priv->rnr_mem0 + BCM6858_BBH_FP_DISPATCH_MASK);
	bcm6858_be32_write(0U, priv->rnr_mem0 + BCM6858_BBH_TAP_C3_TAIL);
	bcm6858_be32_write(0U, priv->rnr_mem0 + BCM6858_BBH_TAP_C4_TAIL);
	bcm6858_be32_write(0U, priv->rnr_mem0 + BCM6858_BBH_TAP_C5_TAIL);
	bcm6858_be32_write(0U, priv->rnr_mem0 + BCM6858_BBH_TAP_C6_TAIL);
	bcm6858_be32_write(0U, priv->rnr_mem0 + BCM6858_BBH_TAP_C7_TAIL);
	bcm6858_be32_write(0U, priv->rnr_mem0 + BCM6858_BBH_TAP_C11_TAIL);
	bcm6858_be32_write(0U, priv->rnr_mem0 + BCM6858_BBH_TAP_C15_TAIL);
	bcm6858_be32_write(0U, priv->rnr_mem0 + BCM6858_BBH_TAP_C10_TAIL);
	bcm6858_be32_write(priv->rx_irq > 0 ? 1U : 0U,
			   priv->rnr_mem0 + BCM6858_BBH_RX_IRQ_ENABLE);
	bcm6858_be32_write(1U, priv->rnr_mem0 + BCM6858_BBH_TX_RING_MODE);
	bcm6858_be32_write(BCM6858_BBH_HOST_TX_RING,
			   priv->rnr_mem0 + BCM6858_BBH_TX_RING_CONS);
	bcm6858_be32_write(priv->fp_policy_flags,
			   priv->rnr_mem0 + BCM6858_BBH_FP_POLICY_FLAGS);
	bcm6858_be32_write(0U, priv->rnr_mem0 + BCM6858_BBH_FP_STAT_V6_HITS);
	bcm6858_be32_write(0U, priv->rnr_mem0 + BCM6858_BBH_FP_STAT_V6_MISS);
	bcm6858_be32_write(0U, priv->rnr_mem0 + BCM6858_BBH_FP_STAT_FAKEIP);
	bcm6858_be32_write(0U, priv->rnr_mem0 + BCM6858_BBH_FP_STAT_QUIC_DROP);
	bcm6858_be32_write(0U, priv->rnr_mem0 + BCM6858_BBH_FP_STAT_VLAN);
	bcm6858_be32_write(0U, priv->rnr_mem0 + BCM6858_BBH_FP_STAT_PPPOE);
	bcm6858_be32_write(0U, priv->rnr_mem0 + BCM6858_BBH_FP_INIT_DONE);
	bcm6858_be32_write(fastpath ? 1U : 0U,
			   priv->rnr_mem0 + BCM6858_BBH_FP_ENABLE);
	bcm6858_be32_write(0U, priv->rnr_mem0 + BCM6858_BBH_FP_STAT_HITS);
	bcm6858_be32_write(0U, priv->rnr_mem0 + BCM6858_BBH_FP_STAT_MISS);
	bcm6858_be32_write(0U, priv->rnr_mem0 + BCM6858_BBH_FP_STAT_NONIP);
	bcm6858_be32_write(0U, priv->rnr_mem0 + BCM6858_BBH_FP_STAT_TXFULL);
	bcm6858_be32_write(0U, priv->rnr_mem0 + BCM6858_BBH_FP_STAT_FREED);
	for (i = BCM6858_BBH_FP_TCAM_VERDICT_W2;
	     i < BCM6858_BBH_FP_TCAM_RULE_HITS + BCM6858_TCAM_RULE_HIT_SLOTS * 4U;
	     i += 4U)
		writel_relaxed(0U, priv->rnr_mem0 + i);
	bcm6858_be32_write(1U, priv->rnr_mem0 + BCM6858_RNR_MEM0_FLAG);
	wmb();

	priv->tx_ring_prod = 0;
	priv->tx_ring_active = true;
	priv->rx_idx = 0;
	priv->rx_synced = false;
	priv->fw_loaded = true;
	priv->rnr_offload_enabled = fastpath ? 1U : 0U;
	strscpy(priv->fw_source, src_name, sizeof(priv->fw_source));
	WRITE_ONCE(priv->use_rx_irq, priv->rx_irq > 0);

	/* Start Runner Core 0 */
	writel_relaxed(0x01ffe701U, rnr0 + BCM6858_RNR_CFG_GLOBAL_CTRL);
	wmb();
	udelay(50);

	/* Enable LAN BBH_RX now that DSPTCHR & Core 0 are live */
	for (i = 0; i < ARRAY_SIZE(bcm6858_lan_hw); i++)
		writel_relaxed(0x3U,
			       bcm6858_bbh_rx(priv, bcm6858_lan_hw[i].bbh) +
			       BCM6858_BBH_RX_ENABLE);
	wmb();

	spin_unlock(&priv->tx_lock);
	spin_unlock_bh(&priv->hw_lock);

	/* Re-arm UBUS_SLV RX IRQs (Q0 + active RSS Q1..Q3) & kick NAPI if up */
	if (READ_ONCE(priv->rx_running) && READ_ONCE(priv->use_rx_irq)) {
		u32 arm_mask = BIT(0);
		unsigned int q;

		spin_lock_irqsave(&priv->ier_lock, ier_flags);
		for (q = 0; q < BCM6858_RX_RSS_QUADS; q++) {
			struct bcm6858_rx_rss_quad *rq = &priv->rx_rss[q];

			if (READ_ONCE(rq->active) && rq->irq > 0)
				arm_mask |= BIT(rq->q_idx);
		}
		writel_relaxed(arm_mask,
			       bcm6858_ubus_slv(priv) + BCM6858_UBUS_SLV_ISR);
		wmb();
		priv->ier_mask |= arm_mask;
		writel_relaxed(priv->ier_mask,
			       bcm6858_ubus_slv(priv) + BCM6858_UBUS_SLV_IER);
		wmb();
		if (priv->napi_dev)
			napi_schedule_irqoff(&priv->rx_napi);
		for (q = 0; q < BCM6858_RX_RSS_QUADS; q++) {
			struct bcm6858_rx_rss_quad *rq = &priv->rx_rss[q];

			if (READ_ONCE(rq->active) && rq->napi_dev)
				napi_schedule_irqoff(&rq->napi);
		}
		spin_unlock_irqrestore(&priv->ier_lock, ier_flags);
	}

	dev_info(priv->dev,
		 "loaded Runner Core 0 FW '%s' (%u words, fastpath=%u, rx_irq=%d, fpm_tx=%u)\n",
		 src_name, words, fastpath ? 1U : 0U,
		 priv->use_rx_irq ? priv->rx_irq : 0,
		 priv->fpm_tx_ready ? 1U : 0U);
	return 0;
}

static int bcm6858_load_rnr_fw_name(struct bcm6858_xrdp_priv *priv,
				    const char *fw_name, bool fastpath)
{
	const struct firmware *fw = NULL;
	int ret;

	ret = fastpath ? request_firmware(&fw, fw_name, priv->dev) :
			 request_firmware_direct(&fw, fw_name, priv->dev);
	if (ret) {
		if (!fastpath) {
			dev_info(priv->dev,
				 "using pure-source built-in BCM6858 Runner host-bridge microcode (%u words)\n",
				 BCM6858_RNR_BRIDGE_BUILTIN_FW_WORD_COUNT);
			return bcm6858_load_rnr_words(
				priv, bcm6858_rnr_bridge_builtin_fw, NULL,
				BCM6858_RNR_BRIDGE_BUILTIN_FW_WORD_COUNT,
				"builtin:rnr_host_bridge", false);
		}
		dev_err(priv->dev,
			"unable to load Runner Core 0 firmware '%s' (%d)\n",
			fw_name, ret);
		return ret;
	}

	if (!fw->size || (fw->size & 3U) ||
	    (fw->size / 4U) > BCM6858_RNR_INST_WORDS) {
		dev_err(priv->dev, "invalid Runner firmware '%s' size %zu\n",
			fw_name, fw->size);
		release_firmware(fw);
		return -EINVAL;
	}

	ret = bcm6858_load_rnr_words(priv, NULL, fw->data,
				     (u32)(fw->size / 4U), fw_name, fastpath);
	release_firmware(fw);
	return ret;
}

/* ------------------------------------------------------------------
 * RX NAPI (GIC SPI 128/129) & TX Datapath
 * ------------------------------------------------------------------ */

static void bcm6858_ier_update(struct bcm6858_xrdp_priv *priv,
			       u32 set_bits, u32 clr_bits)
{
	unsigned long flags;

	spin_lock_irqsave(&priv->ier_lock, flags);
	priv->ier_mask = (priv->ier_mask & ~clr_bits) | set_bits;
	writel_relaxed(priv->ier_mask, bcm6858_ubus_slv(priv) + BCM6858_UBUS_SLV_IER);
	wmb();
	spin_unlock_irqrestore(&priv->ier_lock, flags);
}

static bool bcm6858_pon_rx_intercept(struct bcm6858_xrdp_priv *priv,
				     const u8 *data, u32 len, u32 w3)
{
	const struct bcm6856_xrdp_pon_ops *ops;
	enum bcm6856_xrdp_pon_mode mode;
	u8 wan_flow;

	if (likely(!(w3 & BCM6858_RX_META_WAN)))
		return false;

	wan_flow = (u8)((w3 >> BCM6858_RX_META_FLOW_SHIFT) &
			BCM6858_RX_META_FLOW_MASK);

	if (unlikely(w3 & BCM6858_RX_META_PLOAM)) {
		rcu_read_lock();
		ops = rcu_dereference(bcm6858_pon_ops);
		if (ops && ops->rx_ploam)
			ops->rx_ploam(data, len, ops->ctx);
		rcu_read_unlock();
		return true;
	}

	mode = READ_ONCE(priv->pon_mode);
	if (mode == BCM6856_XRDP_PON_GPON || mode == BCM6856_XRDP_PON_XGPON) {
		u8 omci_flow = READ_ONCE(priv->pon_omci_flow);

		if ((w3 & BCM6858_RX_META_EXC) ||
		    (omci_flow != 0xffU && wan_flow == omci_flow)) {
			rcu_read_lock();
			ops = rcu_dereference(bcm6858_pon_ops);
			if (ops && ops->rx_omci)
				ops->rx_omci(data, len, wan_flow, ops->ctx);
			rcu_read_unlock();
			return true;
		}
	}

	if ((mode == BCM6856_XRDP_PON_EPON1G ||
	     mode == BCM6856_XRDP_PON_EPON10G) && len >= ETH_HLEN) {
		u16 et = get_unaligned_be16(data + 12);

		if (unlikely(et == 0x8808U || et == 0x8809U)) {
			rcu_read_lock();
			ops = rcu_dereference(bcm6858_pon_ops);
			if (ops && ops->rx_oam)
				ops->rx_oam(data, len, wan_flow, et, ops->ctx);
			rcu_read_unlock();
			return true;
		}
	}

	return false;
}

static void bcm6858_bbh_rx_flush_locked(struct bcm6858_xrdp_priv *priv)
{
	u32 i;

	if (!priv->rnr_mem0)
		return;
	for (i = 0; i < BCM6858_BBH_RX_RING_ENTRIES; i++) {
		void __iomem *e = priv->rnr_mem0 + BCM6858_BBH_RX_RING + i * 16U;
		u32 w1 = bcm6858_be32_read(e + 0x04U);

		if (priv->fw_loaded && w1) {
			u32 w0 = bcm6858_be32_read(e + 0x00U);
			u16 bn0 = (u16)((w0 >> 14) & BCM6858_SBPM_BN_MASK);

			if (bn0 < BCM6858_SBPM_MAX_BNS)
				bcm6858_sbpm_free(priv, bn0);
		}
		writel_relaxed(0U, e + 0x00U);
		writel_relaxed(0U, e + 0x04U);
		writel_relaxed(0U, e + 0x08U);
		writel_relaxed(0U, e + 0x0cU);
	}
	priv->rx_idx = 0;
	priv->rx_synced = false;
	wmb();
}

static bool bcm6858_rx_has_pending(struct bcm6858_xrdp_priv *priv)
{
	u32 start = priv->rx_idx & 0xffU;
	int tries, limit = priv->rx_synced ? 1 : BCM6858_BBH_RX_RING_ENTRIES;

	if (READ_ONCE(priv->rx_c3_active)) {
		smp_rmb();
		if (priv->rx_c3_mem) {
			u32 c3_idx = READ_ONCE(priv->rx_c3_cons) & 127U;

			if (bcm6858_be32_read(priv->rx_c3_mem + 0x0800U +
					      (c3_idx << 4) + 0x04U))
				return true;
		}
		return false;
	}

	if (!priv->fw_loaded || !priv->rnr_mem0)
		return false;

	for (tries = 0; tries < limit; tries++) {
		u32 idx = (start + (u32)tries * 4U) & 0xffU;
		void __iomem *e = priv->rnr_mem0 + BCM6858_BBH_RX_RING + (idx << 2);

		if (bcm6858_be32_read(e + 0x04U))
			return true;
	}
	return false;
}

#define BCM6858_RX_BATCH_MAX	64

static int bcm6858_rx_drain(struct bcm6858_xrdp_priv *priv, int budget)
{
	struct sk_buff *batch_skbs[BCM6858_RX_BATCH_MAX];
	struct bcm6858_port *batch_ports[BCM6858_RX_BATCH_MAX];
	u32 batch_lens[BCM6858_RX_BATCH_MAX];
	u32 batch_w3[BCM6858_RX_BATCH_MAX];
	int work = 0, bcnt = 0, c3_drained = 0, bi;
	int bmax = min_t(int, budget, BCM6858_RX_BATCH_MAX);

	if (!priv->fw_loaded || !priv->rnr_mem0)
		return 0;

	/*
	 * High-Throughput Hardware RX DMA Path (Runner Core 3 in Quad 0):
	 * Drains Core 3's 128-slot Cacheable DDR Completion Ring lock-free
	 * with single-pass fused csum_partial_copy_nocheck and ZERO ARM64
	 * SBPM_NEXT / PSRAM / SBPM_FREE MMIO!
	 */
	if (READ_ONCE(priv->rx_c3_active)) {
		smp_rmb();
		if (likely(priv->rx_c3_mem && priv->rx_c3_ddr_va)) {
			while (c3_drained < bmax) {
				u32 cidx = priv->rx_c3_cons & 127U;
				void __iomem *e = priv->rx_c3_mem + 0x0800U +
						  (cidx << 4);
				u32 w1 = bcm6858_be32_read(e + 0x04U);
				u32 slot, w2, w3, len, src_port;
				struct bcm6858_port *port = NULL;
				struct sk_buff *skb;
				bool ddr_synced = false;
				bool intercepted = false;

				if (!w1)
					break;
				dma_rmb();
				slot = bcm6858_be32_read(e + 0x00U) & 127U;
				w2 = bcm6858_be32_read(e + 0x08U);
				w3 = bcm6858_be32_read(e + 0x0cU);
				dma_rmb();
				len = (w1 >> 2) & 0x3fffU;
				src_port = (w2 >> 25) & 0x1fU;
				if (src_port < BCM6858_MAX_PORTS)
					port = priv->ports[src_port];

				if (unlikely((w3 & BCM6858_RX_META_WAN) &&
					     len > 0 &&
					     len <= BCM6858_RX_DMA_MAX_FRAME)) {
					size_t off = (size_t)slot << 11;
					size_t sync_len = min_t(size_t,
								ALIGN(len + 2U, 64U),
								2048U);
					const u8 *src = (const u8 *)priv->rx_c3_ddr_va +
							off + 2U;

					dma_sync_single_for_cpu(
						priv->rx_c3_dma_dev ?: priv->dev,
						priv->rx_c3_ddr_pa + off,
						sync_len, DMA_FROM_DEVICE);
					ddr_synced = true;
					intercepted = bcm6858_pon_rx_intercept(
						priv, src, len, w3);
				}

				if (likely(!intercepted)) {
					if (likely(len > 0 &&
						   len <= BCM6858_RX_DMA_MAX_FRAME &&
						   port && READ_ONCE(port->opened))) {
						skb = napi_alloc_skb(&priv->rx_napi, len);
						if (likely(skb)) {
							size_t off = (size_t)slot << 11;
							size_t sync_len = min_t(
								size_t,
								ALIGN(len + 2U, 64U),
								2048U);
							const u8 *src = (const u8 *)priv->rx_c3_ddr_va +
									off + 2U;
							u8 *dst = skb_put(skb, len);

							if (!ddr_synced)
								dma_sync_single_for_cpu(
									priv->rx_c3_dma_dev ?: priv->dev,
									priv->rx_c3_ddr_pa + off,
									sync_len,
									DMA_FROM_DEVICE);
							if (likely((port->ndev->features & NETIF_F_RXCSUM) &&
								   len > ETH_HLEN)) {
								memcpy(dst, src, ETH_HLEN);
								skb->csum = csum_partial_copy_nocheck(
									src + ETH_HLEN,
									dst + ETH_HLEN,
									len - ETH_HLEN);
								skb->ip_summed = CHECKSUM_COMPLETE;
								skb->csum_complete_sw = 1;
							} else {
								memcpy(dst, src, len);
							}
							if (unlikely(w2 & BIT(23)))
								skb->priority = BCM6858_TCAM_SKB_PRIO_MAGIC |
										((w2 >> 20) & 7U);
							batch_skbs[bcnt] = skb;
							batch_ports[bcnt] = port;
							batch_lens[bcnt] = len;
							batch_w3[bcnt] = 0U;
							bcnt++;
							priv->rx_c3_pkts++;
						} else {
							u64_stats_update_begin(&port->rx_stats.syncp);
							u64_stats_inc(&port->rx_stats.dropped);
							u64_stats_update_end(&port->rx_stats.syncp);
						}
					} else if (port) {
						u64_stats_update_begin(&port->rx_stats.syncp);
						u64_stats_inc(&port->rx_stats.dropped);
						u64_stats_update_end(&port->rx_stats.syncp);
					}
				}

				/* Order DDR reads before releasing completion slot back to Core 3 */
				dma_mb();
				writel_relaxed(0U, e + 0x04U);
				priv->rx_c3_cons = (cidx + 1U) & 127U;
				c3_drained++;
			}

			work += c3_drained - bcnt;
			/* Pipeline-wake Core 3 (0x82283004) while ARM64 processes GRO batch */
			if (c3_drained > 0) {
				wmb();
				writel_relaxed(0U, priv->rnr_regs0 + 0x3004U);
			}
		}
		goto deliver_batch;
	}

	/*
	 * Legacy Core 0 SBPM RX Ring Fallback (0x82200800..0x82200bff, 64 x 16B BE).
	 * Only used when Core 3 rx_dma_engine is inactive (never races SBPM_NEXT!).
	 */
	spin_lock_bh(&priv->hw_lock);
	while (work + bcnt < bmax) {
		u32 start = priv->rx_idx & 0xffU;
		int tries, limit = priv->rx_synced ? 1 : BCM6858_BBH_RX_RING_ENTRIES;
		bool consumed = false;

		for (tries = 0; tries < limit; tries++) {
			u32 idx = (start + (u32)tries * 4U) & 0xffU;
			void __iomem *slot = priv->rnr_mem0 + BCM6858_BBH_RX_RING +
					     (idx << 2);
			u32 w0, w1, w2, w3, len, src_port;
			u16 bn0;
			bool wan_ctrl = false;
			struct bcm6858_port *port = NULL;
			struct sk_buff *skb;

			w1 = bcm6858_be32_read(slot + 0x04U);
			if (!w1)
				continue;

			dma_rmb();
			w0 = bcm6858_be32_read(slot + 0x00U);
			w2 = bcm6858_be32_read(slot + 0x08U);
			w3 = bcm6858_be32_read(slot + 0x0cU);
			dma_rmb();

			/* Release ownership back to Runner Thread 0 (checks [r17+4] == 0) */
			writel_relaxed(0U, slot + 0x04U);
			wmb();

			priv->rx_idx = (u8)((idx + 4U) & 0xffU);
			priv->rx_synced = true;
			consumed = true;

			bn0 = (u16)((w0 >> 14) & BCM6858_SBPM_BN_MASK);
			len = (w1 >> 2) & 0x3fffU;
			src_port = (w2 >> 25) & 0x1fU;
			if (src_port < BCM6858_MAX_PORTS)
				port = priv->ports[src_port];

			if (unlikely(w3 & BCM6858_RX_META_WAN)) {
				enum bcm6856_xrdp_pon_mode m = READ_ONCE(priv->pon_mode);
				u8 wf = (u8)((w3 >> BCM6858_RX_META_FLOW_SHIFT) &
					     BCM6858_RX_META_FLOW_MASK);

				wan_ctrl = !!(w3 & (BCM6858_RX_META_PLOAM |
						    BCM6858_RX_META_EXC)) ||
					   (READ_ONCE(priv->pon_omci_flow) != 0xffU &&
					    wf == READ_ONCE(priv->pon_omci_flow)) ||
					   m == BCM6856_XRDP_PON_EPON1G ||
					   m == BCM6856_XRDP_PON_EPON10G;
			}

			if (unlikely(!len || len > BCM6858_MAX_FRAME ||
				     bn0 >= BCM6858_SBPM_MAX_BNS ||
				     (!wan_ctrl && (!port || !READ_ONCE(port->opened))))) {
				if (bn0 < BCM6858_SBPM_MAX_BNS)
					bcm6858_sbpm_free(priv, bn0);
				if (port) {
					u64_stats_update_begin(&port->rx_stats.syncp);
					u64_stats_inc(&port->rx_stats.dropped);
					u64_stats_update_end(&port->rx_stats.syncp);
				}
				work++;
				break;
			}

			skb = napi_alloc_skb(&priv->rx_napi, len);
			if (!skb) {
				if (port) {
					u64_stats_update_begin(&port->rx_stats.syncp);
					u64_stats_inc(&port->rx_stats.dropped);
					u64_stats_update_end(&port->rx_stats.syncp);
				}
				bcm6858_sbpm_free(priv, bn0);
				work++;
				break;
			}

			if (bcm6858_sbpm_copy_chain(priv, bn0, skb_put(skb, len), len)) {
				dev_kfree_skb_any(skb);
				if (port) {
					u64_stats_update_begin(&port->rx_stats.syncp);
					u64_stats_inc(&port->rx_stats.errors);
					u64_stats_update_end(&port->rx_stats.syncp);
				}
				bcm6858_sbpm_free_async(priv, bn0);
				work++;
				break;
			}
			bcm6858_sbpm_free_async(priv, bn0);

			if (unlikely(w2 & BIT(23)))
				skb->priority = BCM6858_TCAM_SKB_PRIO_MAGIC |
						((w2 >> 20) & 7U);

			batch_skbs[bcnt] = skb;
			batch_ports[bcnt] = port;
			batch_lens[bcnt] = len;
			batch_w3[bcnt] = w3;
			bcnt++;
			break;
		}
		if (!consumed)
			break;
	}
	bcm6858_sbpm_free_wait(priv);
	spin_unlock_bh(&priv->hw_lock);

deliver_batch:
	/* Deliver outside hw_lock so PON PLOAM/OMCI/OAM callbacks & GRO never deadlock */
	for (bi = 0; bi < bcnt; bi++) {
		struct sk_buff *skb = batch_skbs[bi];
		struct bcm6858_port *port = batch_ports[bi];
		u32 len = batch_lens[bi];
		u32 w3 = batch_w3[bi];

		if (unlikely(w3 & BCM6858_RX_META_WAN)) {
			if (bcm6858_pon_rx_intercept(priv, skb->data, len, w3)) {
				dev_kfree_skb_any(skb);
				work++;
				continue;
			}
			if (unlikely(!port || !READ_ONCE(port->opened))) {
				dev_kfree_skb_any(skb);
				work++;
				continue;
			}
		}

		bcm6858_fdb_tap_rx(priv, port, 0U, skb->data, len);
		bcm6858_dpi_tap_rx(priv, (u8)port->lport_id, skb->data, len);
		bcm6858_hw_tap_pkt(priv, (u8)port->lport_id, skb->data, len);
		if (unlikely(bcm6858_netflow_tap_pkt(priv, (u8)port->lport_id,
						     skb->data, len, true))) {
			u64_stats_update_begin(&port->rx_stats.syncp);
			u64_stats_inc(&port->rx_stats.dropped);
			u64_stats_update_end(&port->rx_stats.syncp);
			dev_kfree_skb_any(skb);
			work++;
			continue;
		}
		if (unlikely(skb->ip_summed == CHECKSUM_NONE) &&
		    (port->ndev->features & NETIF_F_RXCSUM) &&
		    len > ETH_HLEN) {
			skb->csum = csum_partial(skb->data + ETH_HLEN,
						 len - ETH_HLEN, 0);
			skb->ip_summed = CHECKSUM_COMPLETE;
			skb->csum_complete_sw = 1;
		}

		skb->protocol = eth_type_trans(skb, port->ndev);
		u64_stats_update_begin(&port->rx_stats.syncp);
		u64_stats_inc(&port->rx_stats.packets);
		u64_stats_add(&port->rx_stats.bytes, len);
		u64_stats_update_end(&port->rx_stats.syncp);
		napi_gro_receive(&priv->rx_napi, skb);
		work++;
	}

	return work;
}

static int bcm6858_rx_poll(struct napi_struct *napi, int budget)
{
	struct bcm6858_xrdp_priv *priv =
		container_of(napi, struct bcm6858_xrdp_priv, rx_napi);
	int work = bcm6858_rx_drain(priv, budget);

	if (work < budget && napi_complete_done(napi, work)) {
		unsigned long flags;

		spin_lock_irqsave(&priv->ier_lock, flags);
		if (!READ_ONCE(priv->stopping) && READ_ONCE(priv->rx_running)) {
			if (READ_ONCE(priv->use_rx_irq)) {
				writel_relaxed(BIT(0), bcm6858_ubus_slv(priv) +
					       BCM6858_UBUS_SLV_ISR);
				wmb();
				priv->ier_mask |= BIT(0);
				writel_relaxed(priv->ier_mask,
					       bcm6858_ubus_slv(priv) +
					       BCM6858_UBUS_SLV_IER);
				wmb();
				/* Race-free head recheck after unmasking GIC_SPI 128 */
				if (bcm6858_rx_has_pending(priv) &&
				    napi_schedule_prep(napi)) {
					priv->ier_mask &= ~BIT(0);
					writel_relaxed(priv->ier_mask,
						       bcm6858_ubus_slv(priv) +
						       BCM6858_UBUS_SLV_IER);
					wmb();
					__napi_schedule_irqoff(napi);
				}
			} else {
				hrtimer_start(&priv->rx_timer,
					      ns_to_ktime(BCM6858_POLL_FAST_NS),
					      HRTIMER_MODE_REL);
			}
		}
		spin_unlock_irqrestore(&priv->ier_lock, flags);
	}
	return work;
}

static bool bcm6858_rx_rss_has_pending(const struct bcm6858_rx_rss_quad *rq)
{
	if (READ_ONCE(rq->active)) {
		smp_rmb();
		if (rq->core_mem) {
			u32 idx = READ_ONCE(rq->cons_idx) & 127U;

			if (bcm6858_be32_read(rq->core_mem + 0x0800U +
					      (idx << 4) + 0x04U))
				return true;
		}
	}
	return false;
}

/*
 * Lockless 4-Quad Symmetric Hardware RSS NAPI (Cores 7/11/15 -> GIC_SPI 129..131 -> CPU 1..3):
 * Drains each Quad's dedicated 128-slot Cacheable DDR Completion Ring completely in
 * parallel with Core 3 (CPU 0) and peer Quads — zero hw_lock, zero SBPM_NEXT MMIO!
 */
static int bcm6858_rx_poll_rss(struct napi_struct *napi, int budget)
{
	struct bcm6858_rx_rss_quad *rq =
		container_of(napi, struct bcm6858_rx_rss_quad, napi);
	struct bcm6858_xrdp_priv *priv = rq->priv;
	struct sk_buff *batch_skbs[BCM6858_RX_BATCH_MAX];
	struct bcm6858_port *batch_ports[BCM6858_RX_BATCH_MAX];
	u32 batch_lens[BCM6858_RX_BATCH_MAX];
	u32 irq_bit = BIT(rq->q_idx);
	u8 rss_slot = rq->q_idx - 1U;
	int work_done = 0;

	while (work_done < budget) {
		int bcnt = 0, drained = 0, bi;
		int bmax = min_t(int, BCM6858_RX_BATCH_MAX, budget - work_done);

		if (unlikely(!READ_ONCE(rq->active)))
			break;
		smp_rmb();
		if (unlikely(!rq->core_mem || !rq->ddr_va))
			break;

		while (drained < bmax) {
			u32 cidx = rq->cons_idx & 127U;
			void __iomem *e = rq->core_mem + 0x0800U + (cidx << 4);
			u32 w1 = bcm6858_be32_read(e + 0x04U);
			u32 slot, w2, w3, len, src_port;
			struct bcm6858_port *port = NULL;
			struct sk_buff *skb;
			bool ddr_synced = false;
			bool intercepted = false;

			if (!w1)
				break;
			dma_rmb();
			slot = bcm6858_be32_read(e + 0x00U) & 127U;
			w2 = bcm6858_be32_read(e + 0x08U);
			w3 = bcm6858_be32_read(e + 0x0cU);
			dma_rmb();
			len = (w1 >> 2) & 0x3fffU;
			src_port = (w2 >> 25) & 0x1fU;
			if (src_port < BCM6858_MAX_PORTS)
				port = priv->ports[src_port];

			if (unlikely((w3 & BCM6858_RX_META_WAN) &&
				     len > 0 &&
				     len <= BCM6858_RX_DMA_MAX_FRAME)) {
				size_t off = (size_t)slot << 11;
				size_t sync_len = min_t(size_t,
							ALIGN(len + 2U, 64U),
							2048U);
				const u8 *src = (const u8 *)rq->ddr_va +
						off + 2U;

				dma_sync_single_for_cpu(rq->dma_dev ?: priv->dev,
							rq->ddr_pa + off,
							sync_len,
							DMA_FROM_DEVICE);
				ddr_synced = true;
				intercepted = bcm6858_pon_rx_intercept(
					priv, src, len, w3);
			}

			if (likely(!intercepted)) {
				if (likely(len > 0 &&
					   len <= BCM6858_RX_DMA_MAX_FRAME &&
					   port && READ_ONCE(port->opened))) {
					skb = napi_alloc_skb(napi, len);
					if (likely(skb)) {
						size_t off = (size_t)slot << 11;
						size_t sync_len = min_t(
							size_t,
							ALIGN(len + 2U, 64U),
							2048U);
						const u8 *src = (const u8 *)rq->ddr_va +
								off + 2U;
						u8 *dst = skb_put(skb, len);

						if (!ddr_synced)
							dma_sync_single_for_cpu(
								rq->dma_dev ?: priv->dev,
								rq->ddr_pa + off,
								sync_len,
								DMA_FROM_DEVICE);
						if (likely((port->ndev->features & NETIF_F_RXCSUM) &&
							   len > ETH_HLEN)) {
							memcpy(dst, src, ETH_HLEN);
							skb->csum = csum_partial_copy_nocheck(
								src + ETH_HLEN,
								dst + ETH_HLEN,
								len - ETH_HLEN);
							skb->ip_summed = CHECKSUM_COMPLETE;
							skb->csum_complete_sw = 1;
						} else {
							memcpy(dst, src, len);
						}
						if (unlikely(w2 & BIT(23)))
							skb->priority = BCM6858_TCAM_SKB_PRIO_MAGIC |
									((w2 >> 20) & 7U);
						batch_skbs[bcnt] = skb;
						batch_ports[bcnt] = port;
						batch_lens[bcnt] = len;
						bcnt++;
						rq->pkts++;
					} else {
						u64_stats_update_begin(&port->rx_rss_stats[rss_slot].syncp);
						u64_stats_inc(&port->rx_rss_stats[rss_slot].dropped);
						u64_stats_update_end(&port->rx_rss_stats[rss_slot].syncp);
					}
				} else if (port) {
					u64_stats_update_begin(&port->rx_rss_stats[rss_slot].syncp);
					u64_stats_inc(&port->rx_rss_stats[rss_slot].dropped);
					u64_stats_update_end(&port->rx_rss_stats[rss_slot].syncp);
				}
			}

			/* Order DDR buffer reads before releasing completion slot back to peer core */
			dma_mb();
			writel_relaxed(0U, e + 0x04U);
			rq->cons_idx = (cidx + 1U) & 127U;
			drained++;
		}

		work_done += drained - bcnt;

		/* Pipeline-wake peer RSS core (Core 7/11/15) while ARM64 processes GRO batch */
		if (drained > 0 && rq->wakeup_reg) {
			wmb();
			writel_relaxed(0U, rq->wakeup_reg);
		}

		for (bi = 0; bi < bcnt; bi++) {
			struct sk_buff *skb = batch_skbs[bi];
			struct bcm6858_port *port = batch_ports[bi];
			u32 len = batch_lens[bi];

			bcm6858_fdb_tap_rx(priv, port, rq->q_idx, skb->data, len);
			bcm6858_dpi_tap_rx(priv, (u8)port->lport_id, skb->data, len);
			bcm6858_hw_tap_pkt(priv, (u8)port->lport_id, skb->data, len);
			if (unlikely(bcm6858_netflow_tap_pkt(priv, (u8)port->lport_id,
							     skb->data, len, true))) {
				u64_stats_update_begin(&port->rx_rss_stats[rss_slot].syncp);
				u64_stats_inc(&port->rx_rss_stats[rss_slot].dropped);
				u64_stats_update_end(&port->rx_rss_stats[rss_slot].syncp);
				dev_kfree_skb_any(skb);
				work_done++;
				continue;
			}
			skb->protocol = eth_type_trans(skb, port->ndev);
			u64_stats_update_begin(&port->rx_rss_stats[rss_slot].syncp);
			u64_stats_inc(&port->rx_rss_stats[rss_slot].packets);
			u64_stats_add(&port->rx_rss_stats[rss_slot].bytes, len);
			u64_stats_update_end(&port->rx_rss_stats[rss_slot].syncp);
			napi_gro_receive(napi, skb);
			work_done++;
		}

		if (drained < bmax)
			break;
	}

	if (work_done < budget && napi_complete_done(napi, work_done)) {
		unsigned long flags;

		spin_lock_irqsave(&priv->ier_lock, flags);
		if (!READ_ONCE(priv->stopping) &&
		    READ_ONCE(priv->rx_running) &&
		    READ_ONCE(rq->active) &&
		    rq->irq > 0) {
			writel_relaxed(irq_bit, bcm6858_ubus_slv(priv) +
				       BCM6858_UBUS_SLV_ISR);
			wmb();
			priv->ier_mask |= irq_bit;
			writel_relaxed(priv->ier_mask,
				       bcm6858_ubus_slv(priv) +
				       BCM6858_UBUS_SLV_IER);
			wmb();
			if (bcm6858_rx_rss_has_pending(rq) &&
			    napi_schedule_prep(napi)) {
				priv->ier_mask &= ~irq_bit;
				writel_relaxed(priv->ier_mask,
					       bcm6858_ubus_slv(priv) +
					       BCM6858_UBUS_SLV_IER);
				wmb();
				__napi_schedule_irqoff(napi);
			}
		}
		spin_unlock_irqrestore(&priv->ier_lock, flags);
	}
	return work_done;
}

static irqreturn_t bcm6858_rx_irq_handler(int irq, void *dev_id)
{
	struct bcm6858_xrdp_priv *priv = dev_id;
	unsigned long flags;

	spin_lock_irqsave(&priv->ier_lock, flags);
	priv->ier_mask &= ~BIT(0);
	writel_relaxed(priv->ier_mask, bcm6858_ubus_slv(priv) + BCM6858_UBUS_SLV_IER);
	writel_relaxed(BIT(0), bcm6858_ubus_slv(priv) + BCM6858_UBUS_SLV_ISR);
	wmb();
	priv->rx_irq_count++;
	if (likely(!READ_ONCE(priv->stopping) && READ_ONCE(priv->rx_running)))
		napi_schedule_irqoff(&priv->rx_napi);
	spin_unlock_irqrestore(&priv->ier_lock, flags);
	return IRQ_HANDLED;
}

static irqreturn_t bcm6858_rx_rss_irq_handler(int irq, void *dev_id)
{
	struct bcm6858_rx_rss_quad *rq = dev_id;
	struct bcm6858_xrdp_priv *priv = rq->priv;
	u32 irq_bit = BIT(rq->q_idx);
	unsigned long flags;

	spin_lock_irqsave(&priv->ier_lock, flags);
	priv->ier_mask &= ~irq_bit;
	writel_relaxed(priv->ier_mask, bcm6858_ubus_slv(priv) + BCM6858_UBUS_SLV_IER);
	writel_relaxed(irq_bit, bcm6858_ubus_slv(priv) + BCM6858_UBUS_SLV_ISR);
	wmb();
	rq->irq_count++;
	if (likely(!READ_ONCE(priv->stopping) &&
		   READ_ONCE(priv->rx_running) &&
		   READ_ONCE(rq->active)))
		napi_schedule_irqoff(&rq->napi);
	spin_unlock_irqrestore(&priv->ier_lock, flags);
	return IRQ_HANDLED;
}

static enum hrtimer_restart bcm6858_rx_timer_cb(struct hrtimer *t)
{
	struct bcm6858_xrdp_priv *priv =
		container_of(t, struct bcm6858_xrdp_priv, rx_timer);

	if (!READ_ONCE(priv->stopping) && READ_ONCE(priv->rx_running))
		napi_schedule(&priv->rx_napi);
	return HRTIMER_NORESTART;
}

static void bcm6858_rx_engine_update_locked(struct bcm6858_xrdp_priv *priv)
{
	bool want = ((priv->open_ports_mask != 0U) || priv->pon_configured) &&
		    !READ_ONCE(priv->stopping);
	unsigned int q;

	if (want && !priv->rx_running) {
		priv->rx_running = true;
		napi_enable(&priv->rx_napi);
		for (q = 0; q < BCM6858_RX_RSS_QUADS; q++) {
			if (priv->rx_rss[q].napi_dev)
				napi_enable(&priv->rx_rss[q].napi);
		}
		if (READ_ONCE(priv->use_rx_irq)) {
			u32 mask = BIT(0);

			for (q = 0; q < BCM6858_RX_RSS_QUADS; q++) {
				if (READ_ONCE(priv->rx_rss[q].active) &&
				    priv->rx_rss[q].irq > 0)
					mask |= BIT(priv->rx_rss[q].q_idx);
			}
			writel_relaxed(mask, bcm6858_ubus_slv(priv) +
				       BCM6858_UBUS_SLV_ISR);
			bcm6858_ier_update(priv, mask, 0U);
		} else {
			hrtimer_start(&priv->rx_timer,
				      ns_to_ktime(BCM6858_POLL_FAST_NS),
				      HRTIMER_MODE_REL);
		}
	} else if (!want && priv->rx_running) {
		priv->rx_running = false;
		bcm6858_ier_update(priv, 0U, BCM6858_RX_IRQ_MASK_ALL);
		hrtimer_cancel(&priv->rx_timer);
		napi_disable(&priv->rx_napi);
		for (q = 0; q < BCM6858_RX_RSS_QUADS; q++) {
			if (priv->rx_rss[q].napi_dev)
				napi_disable(&priv->rx_rss[q].napi);
		}
	}
}

/*
 * Classify packet into Core 1 native 8-Queue Hybrid SP/WRR scheduler (Q7..Q0).
 *   - Explicit Netfilter/QoS mark (bit 27) & Core 0 TCAM QoS take precedence.
 *   - Pure TCP ACKs route to Strict-Priority Q6 so bidirectional RX never starves.
 *   - Control (DNS/DHCP/SSH/ICMP/ARP) routes to Strict-Priority Q7.
 *   - Default unmarked bulk on 10G eth3 routes to Q4 (WRR 12) vs Q2 (WRR 6) on
 *     1G ports so saturated 1G links never head-of-line block 10G bulk TX!
 */
static u8 bcm6858_classify_tx_queue(const struct sk_buff *skb,
				    const struct bcm6858_port *port)
{
	u32 wire_len = skb->len;
	u32 hlen = skb_headlen(skb);
	u8 hdr[96];
	const u8 *data = skb->data;
	u16 et;
	u32 off = ETH_HLEN;
	int vlan_depth;

	if (skb->mark & 0x08000000U)
		return (u8)((skb->mark >> 24) & 7U);

	if ((skb->priority & BCM6858_TCAM_SKB_PRIO_MASK) ==
	    BCM6858_TCAM_SKB_PRIO_MAGIC)
		return (u8)(skb->priority & 7U);

	if (unlikely(hlen < min_t(u32, wire_len, sizeof(hdr)))) {
		u32 clen = min_t(u32, wire_len, sizeof(hdr));

		if (skb_copy_bits(skb, 0, hdr, clen) == 0) {
			data = hdr;
			hlen = clen;
		}
	}
	if (unlikely(hlen < ETH_HLEN))
		return port->is_10g ? 4 : 2;

	et = get_unaligned_be16(data + 12);
	for (vlan_depth = 0;
	     vlan_depth < 2 &&
	     (et == ETH_P_8021Q || et == ETH_P_8021AD) &&
	     hlen >= off + 4U;
	     vlan_depth++) {
		et = get_unaligned_be16(data + off + 2U);
		off += 4U;
	}
	if (et == ETH_P_PPP_SES && hlen >= off + 8U) {
		u16 ppp_proto = get_unaligned_be16(data + off + 6U);

		off += 8U;
		if (ppp_proto == 0x0021U)
			et = ETH_P_IP;
		else if (ppp_proto == 0x0057U)
			et = ETH_P_IPV6;
	}

	if (et == ETH_P_ARP || et == ETH_P_PAE || et == ETH_P_PPP_DISC)
		return 7;

	if (et == ETH_P_IP && hlen >= off + 20U) {
		u8 ihl = (data[off] & 0x0fU) * 4U;
		u8 dscp = data[off + 1U] >> 2;
		u8 proto = data[off + 9U];

		if (dscp >= 48U)
			return 7;
		if (dscp >= 40U)
			return 6;
		if (dscp >= 32U)
			return 5;
		if (dscp >= 24U)
			return 4;
		if (dscp >= 16U)
			return 3;
		if (dscp == 10U || dscp == 12U || dscp == 14U)
			return 1;
		if (dscp == 8U)
			return 0;

		if (proto == IPPROTO_ICMP || proto == IPPROTO_IGMP)
			return 7;
		if (ihl >= 20U && hlen >= off + ihl + 4U &&
		    (proto == IPPROTO_TCP || proto == IPPROTO_UDP)) {
			u16 sp = get_unaligned_be16(data + off + ihl);
			u16 dp = get_unaligned_be16(data + off + ihl + 2U);

			if (sp == 53U || dp == 53U || sp == 67U || dp == 67U ||
			    sp == 68U || dp == 68U || sp == 22U || dp == 22U)
				return 7;
			if (proto == IPPROTO_TCP && wire_len <= off + ihl + 40U)
				return 6;
			if (sp == 443U || dp == 443U)
				return port->is_10g ? 4 : 3;
		}
	} else if (et == ETH_P_IPV6 && hlen >= off + 40U) {
		u8 tc = ((data[off] & 0x0fU) << 4) | (data[off + 1U] >> 4);
		u8 dscp = tc >> 2;
		u8 nexthdr = data[off + 6U];

		if (dscp >= 48U)
			return 7;
		if (dscp >= 40U)
			return 6;
		if (dscp >= 32U)
			return 5;
		if (dscp >= 24U)
			return 4;
		if (dscp >= 16U)
			return 3;
		if (dscp == 10U || dscp == 12U || dscp == 14U)
			return 1;
		if (dscp == 8U)
			return 0;
		if (nexthdr == IPPROTO_ICMPV6)
			return 7;
		if (hlen >= off + 44U &&
		    (nexthdr == IPPROTO_TCP || nexthdr == IPPROTO_UDP)) {
			u16 sp = get_unaligned_be16(data + off + 40U);
			u16 dp = get_unaligned_be16(data + off + 42U);

			if (sp == 53U || dp == 53U || sp == 546U || dp == 546U ||
			    sp == 547U || dp == 547U || sp == 22U || dp == 22U)
				return 7;
			if (nexthdr == IPPROTO_TCP && wire_len <= off + 80U)
				return 6;
			if (sp == 443U || dp == 443U)
				return port->is_10g ? 4 : 3;
		}
	}
	return port->is_10g ? 4 : 2;
}

/* Drain FPM tokens RED-dropped by Core 1 hardware CNPL trTCM policer (17-bit FPM!) */
static void bcm6858_tx_c1_drain_red_locked(struct bcm6858_xrdp_priv *priv)
{
	int budget;

	if (!priv->tx_c1_mem || !priv->fpm)
		return;
	for (budget = 0; budget < 32; budget++) {
		void __iomem *e = priv->tx_c1_mem + 0x0600U +
				  ((priv->tx_c1_red_cons & 31U) << 3);
		u32 w0 = bcm6858_be32_read(e + 0x00U);

		if (!(w0 & BIT(31)))
			break;
		{
			u32 len = bcm6858_be32_read(e + 0x04U);

			writel_relaxed(0U, e + 0x00U);
			priv->tx_c1_red_cons = (priv->tx_c1_red_cons + 1U) & 31U;
			bcm6858_fpm_free_token(priv, w0 & 0x1ffffU,
					       len ? len : 64U);
		}
	}
}

/* Caller must hold priv->tx_lock */
static inline void bcm6858_tx_flush_doorbell_locked(struct bcm6858_xrdp_priv *priv)
{
	if (likely(!priv->tx_doorbell_pending))
		return;
	wmb();
	if (priv->tx_core1_active && priv->tx_c1_wakeup)
		writel_relaxed(0U, priv->tx_c1_wakeup);
	else
		writel_relaxed(1U, priv->rnr_regs0 + BCM6858_RNR_CFG_CPU_WAKEUP);
	priv->tx_doorbell_pending = 0;
}

/*
 * Single-pass fused SG copy + CHECKSUM_PARTIAL completion straight into the
 * write-combining FPM DDR buffer (zero second read pass, zero skb_linearize).
 */
static inline int bcm6858_copy_skb_to_buf(struct sk_buff *skb, u8 *dst)
{
	if (likely(skb->ip_summed == CHECKSUM_PARTIAL)) {
		if (unlikely(skb_csum_is_sctp(skb))) {
			if (skb_csum_hwoffload_help(skb, 0))
				return -EINVAL;
			goto copy_plain;
		}
		{
			int start = skb_checksum_start_offset(skb);
			int csum_off = start + skb->csum_offset;
			__wsum csum;

			if (unlikely(start < 0 || start > (int)skb->len ||
				     csum_off + (int)sizeof(__sum16) > (int)skb->len)) {
				if (skb_checksum_help(skb))
					return -EINVAL;
				goto copy_plain;
			}
			if (start > 0) {
				if (unlikely(skb_is_nonlinear(skb) &&
					     start > (int)skb_headlen(skb)))
					skb_copy_bits(skb, 0, dst, start);
				else
					memcpy(dst, skb->data, start);
			}
			csum = skb_copy_and_csum_bits(skb, start, dst + start,
						      skb->len - start);
			put_unaligned(csum_fold(csum) ?: CSUM_MANGLED_0,
				      (__sum16 *)(dst + csum_off));
			return 0;
		}
	}

copy_plain:
	if (unlikely(skb_is_nonlinear(skb)))
		skb_copy_bits(skb, 0, dst, skb->len);
	else
		memcpy(dst, skb->data, skb->len);
	return 0;
}

static netdev_tx_t bcm6858_ndo_start_xmit(struct sk_buff *skb,
					  struct net_device *ndev)
{
	struct bcm6858_port *port = netdev_priv(ndev);
	struct bcm6858_xrdp_priv *priv = port->priv;
	u8 pad_buf[ETH_ZLEN];
	const u8 *src;
	u32 len, slot_idx, egress, w2_fpm, w2_sbpm_hi;
	void __iomem *slot;
	u16 first_bn = 0, last_bn = 0;
	u8 nblk = 0;
	int i, ret;

	if (unlikely(READ_ONCE(priv->tx_pktgen_quiesced)))
		return NETDEV_TX_BUSY;

	if (unlikely(!priv->fw_loaded || !skb->len || skb->len > BCM6858_MAX_FRAME ||
		     (port->is_pon ? !READ_ONCE(priv->pon_tx_en) :
				     !READ_ONCE(port->link)))) {
		spin_lock_bh(&priv->tx_lock);
		bcm6858_tx_flush_doorbell_locked(priv);
		spin_unlock_bh(&priv->tx_lock);
		u64_stats_update_begin(&port->tx_stats.syncp);
		u64_stats_inc(&port->tx_stats.dropped);
		u64_stats_update_end(&port->tx_stats.syncp);
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	len = max_t(u32, skb->len, ETH_ZLEN);

	/*
	 * BCM68580 per-port BBH_TX BB_ID (matches runner/bcm6858/rnr_host_bridge.S):
	 *   LAN: BB_ID_TX_BBH_n (eth0->BBH4->40, eth1->BBH1->34, eth2->BBH2->36, eth3->BBH0->32)
	 *   WAN: BB_ID_TX_PON_ETH_PD (0x2e) | (tcont_q << 6), W2[25:18] = wan_flow
	 */
	if (port->is_pon) {
		u8 tcont = READ_ONCE(priv->pon_def_tcont);
		u8 wflow = READ_ONCE(priv->pon_def_flow);

		egress = BCM6858_BB_ID_TX_PON_ETH_PD | ((u32)tcont << 6);
		w2_fpm = (u32)wflow << 18;
		w2_sbpm_hi = BIT(30) | w2_fpm;
	} else {
		egress = bcm6858_emac_to_bb_id_tx[port->lport_id];
		w2_fpm = 0U;
		w2_sbpm_hi = BIT(30);
	}

	/* Software fallback CNPL policer when Core 1 tx_qos_engine is inactive */
	if (unlikely(!READ_ONCE(priv->tx_core1_active) &&
		     (READ_ONCE(bcm6858_policer_mask) & BIT(port->lport_id)))) {
		const struct bcm6856_rnr_offload_ops *ops;
		bool drop = false;

		rcu_read_lock();
		ops = rcu_dereference(bcm6858_offload_ops);
		if (ops && ops->police_tx &&
		    ops->police_tx((u8)port->lport_id, (u16)len) == 0)
			drop = true;
		rcu_read_unlock();
		if (drop) {
			spin_lock_bh(&priv->tx_lock);
			bcm6858_tx_flush_doorbell_locked(priv);
			spin_unlock_bh(&priv->tx_lock);
			u64_stats_update_begin(&port->tx_stats.syncp);
			u64_stats_inc(&port->tx_stats.dropped);
			u64_stats_update_end(&port->tx_stats.syncp);
			dev_kfree_skb_any(skb);
			return NETDEV_TX_OK;
		}
	}

	/* Fast path: lock-free FPM Pool 2 DDR TX with fused SG+CSUM & xmit_more */
	if (likely(READ_ONCE(priv->fpm_tx_ready) && priv->fpm && priv->fpm_pool)) {
		u32 raw_tok = readl_relaxed(priv->fpm + BCM6858_FPM_ALLOC_POOL2);

		if (likely(raw_tok & BIT(31))) {
			u32 fpm_idx = (raw_tok >> 12) & 0x1ffffU;
			size_t fpm_off = (size_t)fpm_idx * BCM6858_FPM_CHUNK_SIZE;

			if (likely(fpm_off + 2048U <= priv->fpm_size)) {
				u8 *fpm_dst = (u8 *)priv->fpm_pool + fpm_off;
				bool xmit_more = netdev_xmit_more();

				if (unlikely(bcm6858_copy_skb_to_buf(skb, fpm_dst))) {
					bcm6858_fpm_free_token(priv, fpm_idx, len);
					u64_stats_update_begin(&port->tx_stats.syncp);
					u64_stats_inc(&port->tx_stats.dropped);
					u64_stats_update_end(&port->tx_stats.syncp);
					dev_kfree_skb_any(skb);
					return NETDEV_TX_OK;
				}
				if (unlikely(skb->len < ETH_ZLEN))
					memset(fpm_dst + skb->len, 0,
					       ETH_ZLEN - skb->len);
				dma_wmb();

				if (likely(skb_headlen(skb) >= min_t(u32, skb->len, 240U)))
					bcm6858_dpi_tap_rx(priv, (u8)port->lport_id,
							   skb->data, skb_headlen(skb));
				bcm6858_hw_tap_pkt(priv, (u8)port->lport_id,
						   fpm_dst, len);
				if (unlikely(bcm6858_netflow_tap_pkt(priv, (u8)port->lport_id,
								     fpm_dst, len, false))) {
					bcm6858_fpm_free_token(priv, fpm_idx, len);
					u64_stats_update_begin(&port->tx_stats.syncp);
					u64_stats_inc(&port->tx_stats.dropped);
					u64_stats_update_end(&port->tx_stats.syncp);
					dev_kfree_skb_any(skb);
					return NETDEV_TX_OK;
				}

				spin_lock_bh(&priv->tx_lock);
				if (likely(priv->tx_core1_active && priv->tx_c1_mem &&
					   priv->tx_c1_wakeup)) {
					u8 q = bcm6858_classify_tx_queue(skb, port) & 7U;
					u32 sidx, max_spin;

					if (port->is_pon && q >= 7U)
						q = 6U;
					sidx = priv->tx_c1_prod[q] & 31U;
					slot = priv->tx_c1_mem + 0x0800U +
					       ((u32)q << 9) + (sidx << 4);
					max_spin = (q >= 6U) ? 128U :
						   (port->is_10g ? 160U : 80U);

					bcm6858_tx_c1_drain_red_locked(priv);

					for (i = 0; i < (int)max_spin; i++) {
						if (likely(bcm6858_be32_read(slot + 0x00U) == 0U))
							break;
						if (unlikely(priv->tx_doorbell_pending ||
							     i == 0 || i == 64 || i == 112)) {
							wmb();
							writel_relaxed(0U, priv->tx_c1_wakeup);
							priv->tx_doorbell_pending = 0;
						}
						if (i < 64)
							cpu_relax();
						else
							udelay(1);
					}
					if (unlikely(i == (int)max_spin)) {
						bcm6858_tx_flush_doorbell_locked(priv);
						spin_unlock_bh(&priv->tx_lock);
						bcm6858_fpm_free_token(priv, fpm_idx, len);
						u64_stats_update_begin(&port->tx_stats.syncp);
						u64_stats_inc(&port->tx_stats.dropped);
						u64_stats_update_end(&port->tx_stats.syncp);
						dev_kfree_skb_any(skb);
						return NETDEV_TX_OK;
					}

					bcm6858_be32_write(egress, slot + 0x04U);
					bcm6858_be32_write(w2_fpm, slot + 0x08U);
					bcm6858_be32_write(fpm_idx, slot + 0x0cU);
					dma_wmb();
					bcm6858_be32_write(BIT(31) | (len & 0x3fffU),
							   slot + 0x00U);
					priv->tx_c1_prod[q] = (sidx + 1U) & 31U;
					priv->fpm_tx_pkts++;
					priv->tx_doorbell_pending++;
					if (!xmit_more || priv->tx_doorbell_pending >= 16U) {
						wmb();
						writel_relaxed(0U, priv->tx_c1_wakeup);
						priv->tx_doorbell_pending = 0;
					}
				} else {
					u32 max_spin = port->is_10g ? 200U : 120U;

					slot_idx = priv->tx_ring_prod &
						   (BCM6858_BBH_HOST_TX_ENTRIES - 1U);
					slot = priv->rnr_mem0 + BCM6858_BBH_HOST_TX_RING +
					       (slot_idx << 4);
					for (i = 0; i < (int)max_spin; i++) {
						if (likely(bcm6858_be32_read(slot + 0x00U) == 0U))
							break;
						if (unlikely(priv->tx_doorbell_pending ||
							     i == 0 || i == 64 || i == 128)) {
							wmb();
							writel_relaxed(1U, priv->rnr_regs0 +
								       BCM6858_RNR_CFG_CPU_WAKEUP);
							priv->tx_doorbell_pending = 0;
						}
						if (i < 64)
							cpu_relax();
						else
							udelay(1);
					}
					if (unlikely(i == (int)max_spin)) {
						bcm6858_tx_flush_doorbell_locked(priv);
						spin_unlock_bh(&priv->tx_lock);
						bcm6858_fpm_free_token(priv, fpm_idx, len);
						u64_stats_update_begin(&port->tx_stats.syncp);
						u64_stats_inc(&port->tx_stats.dropped);
						u64_stats_update_end(&port->tx_stats.syncp);
						dev_kfree_skb_any(skb);
						return NETDEV_TX_OK;
					}

					bcm6858_be32_write(egress, slot + 0x04U);
					bcm6858_be32_write(w2_fpm, slot + 0x08U);
					bcm6858_be32_write(fpm_idx, slot + 0x0cU);
					dma_wmb();
					bcm6858_be32_write(BIT(31) | (len & 0x3fffU),
							   slot + 0x00U);
					priv->tx_ring_prod++;
					priv->fpm_tx_pkts++;
					priv->tx_doorbell_pending++;
					if (!xmit_more || priv->tx_doorbell_pending >= 16U) {
						wmb();
						writel_relaxed(1U, priv->rnr_regs0 +
							       BCM6858_RNR_CFG_CPU_WAKEUP);
						priv->tx_doorbell_pending = 0;
					}
				}
				spin_unlock_bh(&priv->tx_lock);

				u64_stats_update_begin(&port->tx_stats.syncp);
				u64_stats_inc(&port->tx_stats.packets);
				u64_stats_add(&port->tx_stats.bytes, skb->len);
				u64_stats_update_end(&port->tx_stats.syncp);
				dev_consume_skb_any(skb);
				return NETDEV_TX_OK;
			}
			bcm6858_fpm_free_token(priv, fpm_idx, len);
		}
		spin_lock_bh(&priv->tx_lock);
		priv->fpm_tx_alloc_fail++;
		spin_unlock_bh(&priv->tx_lock);
	}

	if (skb->ip_summed == CHECKSUM_PARTIAL &&
	    skb_csum_hwoffload_help(skb, 0)) {
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	if (skb_linearize(skb)) {
		u64_stats_update_begin(&port->tx_stats.syncp);
		u64_stats_inc(&port->tx_stats.dropped);
		u64_stats_update_end(&port->tx_stats.syncp);
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	if (skb->len < ETH_ZLEN) {
		memset(pad_buf, 0, sizeof(pad_buf));
		memcpy(pad_buf, skb->data, skb->len);
		src = pad_buf;
		len = ETH_ZLEN;
	} else {
		src = skb->data;
		len = skb->len;
	}

	bcm6858_hw_tap_pkt(priv, (u8)port->lport_id, src, len);
	if (unlikely(bcm6858_netflow_tap_pkt(priv, (u8)port->lport_id,
					     src, len, false))) {
		u64_stats_update_begin(&port->tx_stats.syncp);
		u64_stats_inc(&port->tx_stats.dropped);
		u64_stats_update_end(&port->tx_stats.syncp);
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	/* Fallback path: SBPM PSRAM TX (outer hw_lock -> inner tx_lock) */
	spin_lock_bh(&priv->hw_lock);
	ret = bcm6858_sbpm_alloc_chain(priv, len, src,
				       &first_bn, &last_bn, &nblk);
	if (ret) {
		spin_unlock_bh(&priv->hw_lock);
		u64_stats_update_begin(&port->tx_stats.syncp);
		u64_stats_inc(&port->tx_stats.dropped);
		u64_stats_update_end(&port->tx_stats.syncp);
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	spin_lock(&priv->tx_lock);
	if (priv->tx_core1_active && priv->tx_c1_mem && priv->tx_c1_wakeup) {
		u8 q = bcm6858_classify_tx_queue(skb, port) & 7U;
		u32 sidx;

		if (port->is_pon && q >= 7U)
			q = 6U;
		sidx = priv->tx_c1_prod[q] & 31U;
		slot = priv->tx_c1_mem + 0x0800U + ((u32)q << 9) + (sidx << 4);
		bcm6858_tx_c1_drain_red_locked(priv);
		for (i = 0; i < 128; i++) {
			if (bcm6858_be32_read(slot + 0x00U) == 0U)
				break;
			if (i == 0 || i == 64)
				writel_relaxed(0U, priv->tx_c1_wakeup);
			if (i < 64)
				cpu_relax();
			else
				udelay(1);
		}
		if (unlikely(i == 128)) {
			bcm6858_tx_flush_doorbell_locked(priv);
			spin_unlock(&priv->tx_lock);
			bcm6858_sbpm_free(priv, first_bn);
			spin_unlock_bh(&priv->hw_lock);
			u64_stats_update_begin(&port->tx_stats.syncp);
			u64_stats_inc(&port->tx_stats.dropped);
			u64_stats_update_end(&port->tx_stats.syncp);
			dev_kfree_skb_any(skb);
			return NETDEV_TX_OK;
		}
		bcm6858_be32_write(egress, slot + 0x04U);
		bcm6858_be32_write(w2_sbpm_hi | (last_bn & BCM6858_SBPM_BN_MASK),
				   slot + 0x08U);
		bcm6858_be32_write(BIT(30) | (first_bn & BCM6858_SBPM_BN_MASK),
				   slot + 0x0cU);
		dma_wmb();
		bcm6858_be32_write(BIT(31) | ((u32)nblk << 14) | (len & 0x3fffU),
				   slot + 0x00U);
		priv->tx_c1_prod[q] = (sidx + 1U) & 31U;
		priv->sbpm_tx_pkts++;
		priv->tx_doorbell_pending = 0;
		wmb();
		writel_relaxed(0U, priv->tx_c1_wakeup);
	} else {
		slot_idx = priv->tx_ring_prod & (BCM6858_BBH_HOST_TX_ENTRIES - 1U);
		slot = priv->rnr_mem0 + BCM6858_BBH_HOST_TX_RING + (slot_idx << 4);
		for (i = 0; i < 200; i++) {
			if (likely(bcm6858_be32_read(slot + 0x00U) == 0U))
				break;
			if (i == 0 || i == 100)
				writel_relaxed(1U, priv->rnr_regs0 +
					       BCM6858_RNR_CFG_CPU_WAKEUP);
			if (i < 64)
				cpu_relax();
			else
				udelay(1);
		}
		if (unlikely(i == 200)) {
			bcm6858_tx_flush_doorbell_locked(priv);
			spin_unlock(&priv->tx_lock);
			bcm6858_sbpm_free(priv, first_bn);
			spin_unlock_bh(&priv->hw_lock);
			u64_stats_update_begin(&port->tx_stats.syncp);
			u64_stats_inc(&port->tx_stats.dropped);
			u64_stats_update_end(&port->tx_stats.syncp);
			dev_kfree_skb_any(skb);
			return NETDEV_TX_OK;
		}

		bcm6858_be32_write(egress, slot + 0x04U);
		bcm6858_be32_write(w2_sbpm_hi | (last_bn & BCM6858_SBPM_BN_MASK),
				   slot + 0x08U);
		bcm6858_be32_write(BIT(30) | (first_bn & BCM6858_SBPM_BN_MASK),
				   slot + 0x0cU);
		dma_wmb();
		bcm6858_be32_write(BIT(31) | ((u32)nblk << 14) | (len & 0x3fffU),
				   slot + 0x00U);
		priv->tx_ring_prod++;
		priv->sbpm_tx_pkts++;
		priv->tx_doorbell_pending = 0;
		wmb();
		writel_relaxed(1U, priv->rnr_regs0 + BCM6858_RNR_CFG_CPU_WAKEUP);
	}
	spin_unlock(&priv->tx_lock);
	spin_unlock_bh(&priv->hw_lock);

	u64_stats_update_begin(&port->tx_stats.syncp);
	u64_stats_inc(&port->tx_stats.packets);
	u64_stats_add(&port->tx_stats.bytes, skb->len);
	u64_stats_update_end(&port->tx_stats.syncp);

	dev_consume_skb_any(skb);
	return NETDEV_TX_OK;
}

/* ------------------------------------------------------------------
 * Link management (QEGPHY via phylib + 10G BCM84891L periodic poll)
 * ------------------------------------------------------------------ */

static void bcm6858_adjust_link(struct net_device *ndev)
{
	struct bcm6858_port *port = netdev_priv(ndev);
	struct bcm6858_xrdp_priv *priv = port->priv;
	struct phy_device *phydev = port->phydev;

	if (!phydev)
		return;

	if (phydev->link) {
		if (!port->link || port->speed != phydev->speed ||
		    port->duplex != phydev->duplex) {
			bcm6858_lport_port_enable(priv, port->lport_id, false);
			bcm6858_lport_port_set_speed(priv, port->lport_id,
						     phydev->speed,
						     phydev->duplex);
			bcm6858_lport_port_enable(priv, port->lport_id, true);
			port->link = 1;
			port->speed = phydev->speed;
			port->duplex = phydev->duplex;
			phy_print_status(phydev);
		}
	} else if (port->link) {
		bcm6858_lport_port_enable(priv, port->lport_id, false);
		port->link = 0;
		port->speed = SPEED_UNKNOWN;
		port->duplex = DUPLEX_UNKNOWN;
		phy_print_status(phydev);
	}
}

static void bcm6858_link_work_fn(struct work_struct *work)
{
	struct bcm6858_xrdp_priv *priv =
		container_of(work, struct bcm6858_xrdp_priv, link_work.work);
	struct bcm6858_port *p10g = priv->ports[4];
	int link = 0, speed = SPEED_UNKNOWN, duplex = DUPLEX_UNKNOWN;

	if (READ_ONCE(priv->stopping))
		return;

	/* Poll BCM84891L B0 link/speed for eth3 (LPORT 4) */
	if (p10g && READ_ONCE(p10g->opened) && priv->xgphy.fw_ready) {
		if (!bcm6858_bcm84891l_poll_link(priv, &link, &speed, &duplex)) {
			if (link) {
				if (!p10g->link || p10g->speed != speed ||
				    p10g->duplex != duplex) {
					bcm6858_lport_port_enable(priv, 4U, false);
					bcm6858_lport_port_set_speed(priv, 4U,
								     speed, duplex);
					bcm6858_lport_port_enable(priv, 4U, true);
					p10g->link = 1;
					p10g->speed = speed;
					p10g->duplex = duplex;
					netif_carrier_on(p10g->ndev);
					netdev_info(p10g->ndev,
						    "Link is Up - %dMbps/%s\n",
						    speed,
						    duplex == DUPLEX_FULL ?
						    "Full" : "Half");
				}
			} else if (p10g->link) {
				bcm6858_lport_port_enable(priv, 4U, false);
				p10g->link = 0;
				p10g->speed = SPEED_UNKNOWN;
				p10g->duplex = DUPLEX_UNKNOWN;
				netif_carrier_off(p10g->ndev);
				netdev_info(p10g->ndev, "Link is Down\n");
			}
		}
	}

	if (!READ_ONCE(priv->stopping))
		schedule_delayed_work(&priv->link_work, HZ);
}

/* ------------------------------------------------------------------
 * net_device_ops & ethtool_ops (64-bit hardware LPORT MIB stats)
 * ------------------------------------------------------------------ */

static int bcm6858_ndo_open(struct net_device *ndev)
{
	struct bcm6858_port *port = netdev_priv(ndev);
	struct bcm6858_xrdp_priv *priv = port->priv;

	if (!port->is_pon && !port->is_10g) {
		struct phy_device *phydev = NULL;

		if (port->phy_np)
			phydev = of_phy_connect(ndev, port->phy_np,
						bcm6858_adjust_link, 0,
						port->phy_mode);
		else if (priv->mdio.mii_bus) {
			char phy_id[MII_BUS_ID_SIZE + 4];

			snprintf(phy_id, sizeof(phy_id), PHY_ID_FMT,
				 priv->mdio.mii_bus->id, port->phy_addr);
			phydev = phy_connect(ndev, phy_id, bcm6858_adjust_link,
					     port->phy_mode);
		}
		if (IS_ERR_OR_NULL(phydev)) {
			netdev_err(ndev, "failed to connect QEGPHY addr %u\n",
				   port->phy_addr);
			return phydev ? PTR_ERR(phydev) : -ENODEV;
		}
		port->phydev = phydev;
		phy_start(phydev);
	} else {
		if (port->is_10g && !priv->xgphy.fw_ready) {
			priv->xgphy_open_tried = true;
			if (!priv->merlin_ucode_loaded)
				(void)bcm6858_lport_merlin_init(priv);
			(void)bcm6858_bcm84891l_init(priv, (u8)port->phy_addr,
						     port->mdi_pair_swap);
		}
		if (!port->is_pon)
			netif_carrier_off(ndev);
	}

	mutex_lock(&priv->state_lock);
	WRITE_ONCE(port->opened, true);
	priv->open_ports_mask |= BIT(port->lport_id);
	bcm6858_rx_engine_update_locked(priv);
	mutex_unlock(&priv->state_lock);

	netif_start_queue(ndev);
	return 0;
}

static int bcm6858_ndo_stop(struct net_device *ndev)
{
	struct bcm6858_port *port = netdev_priv(ndev);
	struct bcm6858_xrdp_priv *priv = port->priv;

	netif_stop_queue(ndev);

	mutex_lock(&priv->state_lock);
	WRITE_ONCE(port->opened, false);
	priv->open_ports_mask &= ~BIT(port->lport_id);
	bcm6858_rx_engine_update_locked(priv);
	mutex_unlock(&priv->state_lock);

	if (port->phydev) {
		phy_stop(port->phydev);
		phy_disconnect(port->phydev);
		port->phydev = NULL;
	}
	if (!port->is_pon) {
		bcm6858_lport_port_enable(priv, port->lport_id, false);
		port->link = 0;
		netif_carrier_off(ndev);
	}
	return 0;
}

static int bcm6858_ndo_change_mtu(struct net_device *ndev, int new_mtu)
{
	struct bcm6858_port *port = netdev_priv(ndev);
	u32 max_frame = (u32)new_mtu + ETH_HLEN + VLAN_HLEN + ETH_FCS_LEN;

	WRITE_ONCE(ndev->mtu, new_mtu);
	if (!port->is_pon) {
		void __iomem *rx = bcm6858_bbh_rx(port->priv, port->bbh_id);
		u32 bbh_max = clamp_t(u32, max_frame, 1536U, 2048U);
		u32 reg = (bbh_max << 16) | bbh_max;

		bcm6858_lport_port_set_mtu(port->priv, port->lport_id, max_frame);
		writel_relaxed(reg, rx + BCM6858_BBH_RX_MAXPKT0);
		writel_relaxed(reg, rx + BCM6858_BBH_RX_MAXPKT1);
		wmb();
	}
	return 0;
}

static void bcm6858_ndo_get_stats64(struct net_device *ndev,
				    struct rtnl_link_stats64 *s)
{
	struct bcm6858_port *port = netdev_priv(ndev);
	struct bcm6858_xrdp_priv *priv = port->priv;

	if (!port->is_pon) {
		struct bcm6858_mib_shadow mib = {};

		bcm6858_lport_read_mib(priv, port->lport_id, &mib);
		s->rx_packets = mib.rx_packets;
		s->rx_bytes = mib.rx_bytes;
		s->multicast = mib.rx_multicast;
		s->rx_crc_errors = mib.rx_fcs_errors;
		s->rx_frame_errors = mib.rx_align_errors;
		s->rx_over_errors = mib.rx_overrun;
		s->rx_length_errors = mib.rx_mtu_errors;
		s->rx_errors = mib.rx_fcs_errors + mib.rx_align_errors +
			       mib.rx_overrun + mib.rx_jabber + mib.rx_mtu_errors;
		s->tx_packets = mib.tx_packets;
		s->tx_bytes = mib.tx_bytes;
		s->tx_errors = mib.tx_fcs_errors + mib.tx_overrun + mib.tx_jabber;
	} else {
		unsigned int start, q;
		u64 rx_p, rx_b, rx_d, rx_e, tx_p, tx_b, tx_d, off_p, off_b;

		do {
			start = u64_stats_fetch_begin(&port->rx_stats.syncp);
			rx_p = u64_stats_read(&port->rx_stats.packets);
			rx_b = u64_stats_read(&port->rx_stats.bytes);
			rx_d = u64_stats_read(&port->rx_stats.dropped);
			rx_e = u64_stats_read(&port->rx_stats.errors);
		} while (u64_stats_fetch_retry(&port->rx_stats.syncp, start));

		for (q = 0; q < BCM6858_RX_RSS_QUADS; q++) {
			u64 qp, qb, qd, qe;

			do {
				start = u64_stats_fetch_begin(&port->rx_rss_stats[q].syncp);
				qp = u64_stats_read(&port->rx_rss_stats[q].packets);
				qb = u64_stats_read(&port->rx_rss_stats[q].bytes);
				qd = u64_stats_read(&port->rx_rss_stats[q].dropped);
				qe = u64_stats_read(&port->rx_rss_stats[q].errors);
			} while (u64_stats_fetch_retry(&port->rx_rss_stats[q].syncp, start));
			rx_p += qp;
			rx_b += qb;
			rx_d += qd;
			rx_e += qe;
		}

		do {
			start = u64_stats_fetch_begin(&port->pon_offload_rx_stats.syncp);
			off_p = u64_stats_read(&port->pon_offload_rx_stats.packets);
			off_b = u64_stats_read(&port->pon_offload_rx_stats.bytes);
		} while (u64_stats_fetch_retry(&port->pon_offload_rx_stats.syncp, start));

		do {
			start = u64_stats_fetch_begin(&port->tx_stats.syncp);
			tx_p = u64_stats_read(&port->tx_stats.packets);
			tx_b = u64_stats_read(&port->tx_stats.bytes);
			tx_d = u64_stats_read(&port->tx_stats.dropped);
		} while (u64_stats_fetch_retry(&port->tx_stats.syncp, start));

		s->rx_packets = rx_p + off_p;
		s->rx_bytes = rx_b + off_b;
		s->rx_dropped = rx_d;
		s->rx_errors = rx_e;
		s->tx_packets = tx_p;
		s->tx_bytes = tx_b;
		s->tx_dropped = tx_d;
	}
}

static int bcm6858_ndo_setup_tc(struct net_device *ndev,
				enum tc_setup_type type, void *type_data)
{
	struct bcm6858_port *port = netdev_priv(ndev);
	const struct bcm6856_rnr_offload_ops *ops;
	struct module *owner = NULL;
	int (*setup_tc)(struct net_device *ndev, u8 port_id,
			enum tc_setup_type type, void *type_data);
	int ret;

	if (type != TC_SETUP_FT && type != TC_SETUP_CLSFLOWER)
		return -EOPNOTSUPP;

	mutex_lock(&bcm6858_offload_lock);
	ops = rcu_dereference_protected(bcm6858_offload_ops,
					lockdep_is_held(&bcm6858_offload_lock));
	if (!ops || !ops->setup_tc) {
		mutex_unlock(&bcm6858_offload_lock);
		return -EOPNOTSUPP;
	}
	owner = ops->owner;
	if (owner && !try_module_get(owner)) {
		mutex_unlock(&bcm6858_offload_lock);
		return -ENODEV;
	}
	setup_tc = ops->setup_tc;
	mutex_unlock(&bcm6858_offload_lock);

	ret = setup_tc(ndev, (u8)port->lport_id, type, type_data);
	if (owner)
		module_put(owner);
	return ret;
}

static int bcm6858_ndo_eth_ioctl(struct net_device *ndev, struct ifreq *ifr,
				 int cmd)
{
	struct bcm6858_port *port = netdev_priv(ndev);

	if (port->is_pon || port->is_10g)
		return -EOPNOTSUPP;
	return phy_do_ioctl_running(ndev, ifr, cmd);
}

static const struct net_device_ops bcm6858_netdev_ops = {
	.ndo_open		= bcm6858_ndo_open,
	.ndo_stop		= bcm6858_ndo_stop,
	.ndo_start_xmit		= bcm6858_ndo_start_xmit,
	.ndo_set_mac_address	= eth_mac_addr,
	.ndo_validate_addr	= eth_validate_addr,
	.ndo_eth_ioctl		= bcm6858_ndo_eth_ioctl,
	.ndo_change_mtu		= bcm6858_ndo_change_mtu,
	.ndo_get_stats64	= bcm6858_ndo_get_stats64,
	.ndo_setup_tc		= bcm6858_ndo_setup_tc,
};

static const char *const bcm6858_ethtool_stat_names[] = {
	"mib_rx_packets", "mib_rx_bytes", "mib_rx_unicast", "mib_rx_multicast",
	"mib_rx_broadcast", "mib_rx_fcs_errors", "mib_rx_align_errors",
	"mib_rx_overrun", "mib_rx_jabber", "mib_rx_mtu_errors",
	"mib_tx_packets", "mib_tx_bytes", "mib_tx_unicast", "mib_tx_multicast",
	"mib_tx_broadcast", "mib_tx_fcs_errors", "mib_tx_overrun", "mib_tx_jabber",
};

static void bcm6858_get_drvinfo(struct net_device *ndev,
				struct ethtool_drvinfo *info)
{
	strscpy(info->driver, BCM6858_DRV_NAME, sizeof(info->driver));
	strscpy(info->version, BCM6858_DRV_VERSION, sizeof(info->version));
}

static int bcm6858_get_sset_count(struct net_device *ndev, int sset)
{
	if (sset == ETH_SS_STATS)
		return ARRAY_SIZE(bcm6858_ethtool_stat_names);
	return -EOPNOTSUPP;
}

static void bcm6858_get_strings(struct net_device *ndev, u32 sset, u8 *data)
{
	unsigned int i;

	if (sset != ETH_SS_STATS)
		return;
	for (i = 0; i < ARRAY_SIZE(bcm6858_ethtool_stat_names); i++)
		ethtool_puts(&data, bcm6858_ethtool_stat_names[i]);
}

static void bcm6858_get_ethtool_stats(struct net_device *ndev,
				      struct ethtool_stats *stats, u64 *data)
{
	struct bcm6858_port *port = netdev_priv(ndev);
	struct bcm6858_mib_shadow m = {};

	if (!port->is_pon) {
		bcm6858_lport_read_mib(port->priv, port->lport_id, &m);
	} else {
		struct rtnl_link_stats64 s = {};

		bcm6858_ndo_get_stats64(ndev, &s);
		m.rx_packets = s.rx_packets;
		m.rx_bytes = s.rx_bytes;
		m.rx_fcs_errors = s.rx_errors;
		m.tx_packets = s.tx_packets;
		m.tx_bytes = s.tx_bytes;
	}

	data[0] = m.rx_packets;
	data[1] = m.rx_bytes;
	data[2] = m.rx_unicast;
	data[3] = m.rx_multicast;
	data[4] = m.rx_broadcast;
	data[5] = m.rx_fcs_errors;
	data[6] = m.rx_align_errors;
	data[7] = m.rx_overrun;
	data[8] = m.rx_jabber;
	data[9] = m.rx_mtu_errors;
	data[10] = m.tx_packets;
	data[11] = m.tx_bytes;
	data[12] = m.tx_unicast;
	data[13] = m.tx_multicast;
	data[14] = m.tx_broadcast;
	data[15] = m.tx_fcs_errors;
	data[16] = m.tx_overrun;
	data[17] = m.tx_jabber;
}

static int bcm6858_get_link_ksettings(struct net_device *ndev,
				      struct ethtool_link_ksettings *cmd)
{
	struct bcm6858_port *port = netdev_priv(ndev);

	if (port->phydev)
		return phy_ethtool_get_link_ksettings(ndev, cmd);

	ethtool_link_ksettings_zero_link_mode(cmd, supported);
	ethtool_link_ksettings_zero_link_mode(cmd, advertising);
	if (port->is_pon) {
		ethtool_link_ksettings_add_link_mode(cmd, supported, FIBRE);
		ethtool_link_ksettings_add_link_mode(cmd, supported, 10000baseSR_Full);
		ethtool_link_ksettings_add_link_mode(cmd, supported, 2500baseX_Full);
		ethtool_link_ksettings_add_link_mode(cmd, supported, 1000baseX_Full);
		ethtool_link_ksettings_add_link_mode(cmd, advertising, FIBRE);
		cmd->base.port = PORT_FIBRE;
		cmd->base.autoneg = AUTONEG_DISABLE;
	} else if (port->is_10g) {
		ethtool_link_ksettings_add_link_mode(cmd, supported, TP);
		ethtool_link_ksettings_add_link_mode(cmd, supported, Autoneg);
		ethtool_link_ksettings_add_link_mode(cmd, supported, 10000baseT_Full);
		ethtool_link_ksettings_add_link_mode(cmd, supported, 5000baseT_Full);
		ethtool_link_ksettings_add_link_mode(cmd, supported, 2500baseT_Full);
		ethtool_link_ksettings_add_link_mode(cmd, supported, 1000baseT_Full);
		ethtool_link_ksettings_add_link_mode(cmd, supported, 100baseT_Full);
		ethtool_link_ksettings_add_link_mode(cmd, advertising, TP);
		ethtool_link_ksettings_add_link_mode(cmd, advertising, Autoneg);
		ethtool_link_ksettings_add_link_mode(cmd, advertising, 10000baseT_Full);
		ethtool_link_ksettings_add_link_mode(cmd, advertising, 2500baseT_Full);
		ethtool_link_ksettings_add_link_mode(cmd, advertising, 1000baseT_Full);
		cmd->base.port = PORT_TP;
		cmd->base.autoneg = AUTONEG_ENABLE;
		cmd->base.phy_address = (u8)port->phy_addr;
	} else {
		cmd->base.port = PORT_TP;
		cmd->base.autoneg = AUTONEG_ENABLE;
	}
	cmd->base.speed = port->link ? port->speed : SPEED_UNKNOWN;
	cmd->base.duplex = port->link ? port->duplex : DUPLEX_UNKNOWN;
	return 0;
}

static int bcm6858_set_link_ksettings(struct net_device *ndev,
				      const struct ethtool_link_ksettings *cmd)
{
	struct bcm6858_port *port = netdev_priv(ndev);

	if (!port->phydev)
		return -EOPNOTSUPP;
	return phy_ethtool_set_link_ksettings(ndev, cmd);
}

static int bcm6858_nway_reset(struct net_device *ndev)
{
	struct bcm6858_port *port = netdev_priv(ndev);

	if (!port->phydev)
		return -EOPNOTSUPP;
	return phy_ethtool_nway_reset(ndev);
}

static const struct ethtool_ops bcm6858_ethtool_ops = {
	.get_drvinfo		= bcm6858_get_drvinfo,
	.get_link		= ethtool_op_get_link,
	.get_sset_count		= bcm6858_get_sset_count,
	.get_strings		= bcm6858_get_strings,
	.get_ethtool_stats	= bcm6858_get_ethtool_stats,
	.get_link_ksettings	= bcm6858_get_link_ksettings,
	.set_link_ksettings	= bcm6858_set_link_ksettings,
	.nway_reset		= bcm6858_nway_reset,
};

/* ------------------------------------------------------------------
 * Shared bcm685xx_xrdp_core Backend Ops Implementation
 * ------------------------------------------------------------------ */

static int bcm6858_do_register_offload(const struct bcm6856_rnr_offload_ops *ops)
{
	const struct bcm6856_rnr_offload_ops *cur;
	int ret = 0;

	if (!ops || !ops->setup_tc)
		return -EINVAL;

	mutex_lock(&bcm6858_offload_lock);
	cur = rcu_dereference_protected(bcm6858_offload_ops,
					lockdep_is_held(&bcm6858_offload_lock));
	if (cur && cur != ops)
		ret = -EBUSY;
	else
		rcu_assign_pointer(bcm6858_offload_ops, ops);
	mutex_unlock(&bcm6858_offload_lock);
	return ret;
}

static void bcm6858_do_unregister_offload(const struct bcm6856_rnr_offload_ops *ops)
{
	const struct bcm6856_rnr_offload_ops *cur;
	bool removed = false;

	mutex_lock(&bcm6858_offload_lock);
	cur = rcu_dereference_protected(bcm6858_offload_ops,
					lockdep_is_held(&bcm6858_offload_lock));
	if (cur == ops) {
		WRITE_ONCE(bcm6858_policer_mask, 0U);
		RCU_INIT_POINTER(bcm6858_offload_ops, NULL);
		removed = true;
	}
	mutex_unlock(&bcm6858_offload_lock);
	if (removed)
		synchronize_rcu();
}

static void bcm6858_do_set_policer_mask(u32 mask)
{
	WRITE_ONCE(bcm6858_policer_mask, mask);
}

static int bcm6858_do_netdev_port_id(struct net_device *ndev, u8 *port_id)
{
	struct net_device *cur = ndev;
	struct bcm6858_port *port;
	int depth;

	for (depth = 0; depth < 4 && cur && is_vlan_dev(cur); depth++)
		cur = vlan_dev_real_dev(cur);

	if (!cur || cur->netdev_ops != &bcm6858_netdev_ops)
		return -ENODEV;

	port = netdev_priv(cur);
	if (port_id)
		*port_id = (u8)port->lport_id;
	return 0;
}

static void bcm6858_write_smac_slot(struct bcm6858_xrdp_priv *priv, u8 slot,
				    const u8 *mac)
{
	void __iomem *dst = priv->rnr_mem0 + BCM6858_BBH_PORT_SMAC_TBL +
			    (u32)slot * 8U;
	u32 hi = ((u32)mac[0] << 24) | ((u32)mac[1] << 16) |
		 ((u32)mac[2] << 8) | mac[3];
	u32 lo = ((u32)mac[4] << 24) | ((u32)mac[5] << 16);

	memcpy(priv->smac_tbl[slot], mac, ETH_ALEN);
	priv->smac_valid_mask |= BIT(slot);
	if (priv->rnr_mem0) {
		bcm6858_be32_write(hi, dst);
		bcm6858_be32_write(lo, dst + 4U);
		wmb();
	}
	if (priv->ipc_ddr_va && slot < 8U) {
		u8 *mdst = (u8 *)priv->ipc_ddr_va + 0xb440U + (u32)slot * 8U;

		memcpy(mdst, mac, ETH_ALEN);
		mdst[6] = 0;
		mdst[7] = 0;
		dma_wmb();
	}
}

static int bcm6858_do_alloc_smac_idx(const u8 *mac, u8 *idx_out)
{
	struct bcm6858_xrdp_priv *priv;
	u8 i, free_slot = 0xff;

	if (!mac || !idx_out)
		return -EINVAL;

	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (!priv) {
		mutex_unlock(&bcm6858_offload_lock);
		return -ENODEV;
	}
	spin_lock_bh(&priv->hw_lock);
	for (i = 0; i < BCM6858_BBH_SMAC_SLOTS; i++) {
		if ((priv->smac_valid_mask & BIT(i)) &&
		    ether_addr_equal(priv->smac_tbl[i], mac)) {
			priv->smac_refcnt[i]++;
			*idx_out = i;
			spin_unlock_bh(&priv->hw_lock);
			mutex_unlock(&bcm6858_offload_lock);
			return 0;
		}
		if (!(priv->active_port_mask & BIT(i)) &&
		    !(priv->smac_valid_mask & BIT(i)) &&
		    free_slot == 0xff)
			free_slot = i;
	}
	if (free_slot == 0xff) {
		spin_unlock_bh(&priv->hw_lock);
		mutex_unlock(&bcm6858_offload_lock);
		return -ENOSPC;
	}
	bcm6858_write_smac_slot(priv, free_slot, mac);
	priv->smac_refcnt[free_slot] = 1;
	*idx_out = free_slot;
	spin_unlock_bh(&priv->hw_lock);
	mutex_unlock(&bcm6858_offload_lock);
	return 0;
}

static void bcm6858_do_free_smac_idx(u8 idx)
{
	struct bcm6858_xrdp_priv *priv;

	if (idx >= BCM6858_BBH_SMAC_SLOTS)
		return;
	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (priv) {
		spin_lock_bh(&priv->hw_lock);
		if (priv->smac_refcnt[idx] > 0)
			priv->smac_refcnt[idx]--;
		if (priv->smac_refcnt[idx] == 0 &&
		    !(priv->active_port_mask & BIT(idx))) {
			priv->smac_valid_mask &= ~BIT(idx);
			memset(priv->smac_tbl[idx], 0, ETH_ALEN);
		}
		spin_unlock_bh(&priv->hw_lock);
	}
	mutex_unlock(&bcm6858_offload_lock);
}

static int bcm6858_do_alloc_encap_idx(u16 vlan_id, u16 pppoe_sid, u8 *idx_out)
{
	struct bcm6858_xrdp_priv *priv;
	u32 val = (((u32)(vlan_id & 0x0fffU)) << 16) | (u32)pppoe_sid;
	u8 i, free_slot = 0xff;

	if (!idx_out)
		return -EINVAL;
	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (!priv || !priv->rnr_mem0) {
		mutex_unlock(&bcm6858_offload_lock);
		return -ENODEV;
	}
	spin_lock_bh(&priv->hw_lock);
	for (i = 0; i < BCM6858_BBH_ENCAP_SLOTS; i++) {
		if ((priv->encap_valid_mask & BIT(i)) &&
		    priv->encap_tbl[i] == val) {
			priv->encap_refcnt[i]++;
			*idx_out = i;
			spin_unlock_bh(&priv->hw_lock);
			mutex_unlock(&bcm6858_offload_lock);
			return 0;
		}
		if (!(priv->encap_valid_mask & BIT(i)) && free_slot == 0xff)
			free_slot = i;
	}
	if (free_slot == 0xff) {
		spin_unlock_bh(&priv->hw_lock);
		mutex_unlock(&bcm6858_offload_lock);
		return -ENOSPC;
	}
	priv->encap_tbl[free_slot] = val;
	priv->encap_valid_mask |= BIT(free_slot);
	priv->encap_refcnt[free_slot] = 1;
	bcm6858_be32_write(val, priv->rnr_mem0 + BCM6858_BBH_ENCAP_TBL +
			   (u32)free_slot * 4U);
	wmb();
	*idx_out = free_slot;
	spin_unlock_bh(&priv->hw_lock);
	mutex_unlock(&bcm6858_offload_lock);
	return 0;
}

static void bcm6858_do_free_encap_idx(u8 idx)
{
	struct bcm6858_xrdp_priv *priv;

	if (idx >= BCM6858_BBH_ENCAP_SLOTS)
		return;
	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (priv) {
		spin_lock_bh(&priv->hw_lock);
		if (priv->encap_refcnt[idx] > 0)
			priv->encap_refcnt[idx]--;
		if (priv->encap_refcnt[idx] == 0 &&
		    (priv->encap_valid_mask & BIT(idx))) {
			priv->encap_valid_mask &= ~BIT(idx);
			priv->encap_tbl[idx] = 0;
			if (priv->rnr_mem0)
				writel_relaxed(0U, priv->rnr_mem0 +
					       BCM6858_BBH_ENCAP_TBL +
					       (u32)idx * 4U);
		}
		spin_unlock_bh(&priv->hw_lock);
	}
	mutex_unlock(&bcm6858_offload_lock);
}

static int bcm6858_do_set_fastpath(bool enable)
{
	struct bcm6858_xrdp_priv *priv;
	int ret;

	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (!priv) {
		mutex_unlock(&bcm6858_offload_lock);
		return -ENODEV;
	}
	ret = bcm6858_load_rnr_fw_name(priv,
				       enable ? BCM6858_RNR_FW_FASTPATH :
						BCM6858_RNR_FW_NAME,
				       enable);
	mutex_unlock(&bcm6858_offload_lock);
	return ret;
}

static phys_addr_t bcm6858_do_get_fpm_phys(void)
{
	struct bcm6858_xrdp_priv *priv;
	phys_addr_t phys = 0;

	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (priv && priv->fpm_tx_ready)
		phys = priv->fpm_phys;
	mutex_unlock(&bcm6858_offload_lock);
	return phys;
}

static bool bcm6858_do_rnr_is_powered(int core)
{
	u32 quad_dev, z0 = 0;

	if (core < 0 || core >= BCM6858_RNR_NUM_CORES)
		return false;
	quad_dev = BCM6858_BPCM_DEV_XRDP_QUAD0 + (u32)(core >> 2);
	/* BCM68580 BPCM Zone 0 control is word 0x10 (verified vs stock ReadZoneRegister) */
	if (bcm6858_pmc_bpcm_read(quad_dev, 0x10U, &z0))
		return core == 0;
	return !!(z0 & BIT(26));
}

static void bcm6858_do_set_dispatch_mask(u32 mask)
{
	struct bcm6858_xrdp_priv *priv;

	/*
	 * Keep BIT(4) masked on BCM68580 (Core 4 hash_l2_fdb uses ARM64 host RX
	 * dedup tap). All other worker taps (Core 1 TX, Core 3 Q0 RX, Core 5 DoS,
	 * Core 6 M2U, Core 7/11/15 Q1..Q3 RSS, Core 10 10G tap) route through the
	 * 48 KiB Coherent DDR IPC Arena with ZERO peer-Runner UBUS4 stalls!
	 */
	mask &= ~BIT(4);

	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (priv && priv->rnr_mem0) {
		spin_lock_bh(&priv->hw_lock);
		priv->fp_dispatch_mask = mask;
		bcm6858_be32_write(mask, priv->rnr_mem0 +
				   BCM6858_BBH_FP_DISPATCH_MASK);
		wmb();
		spin_unlock_bh(&priv->hw_lock);
	}
	mutex_unlock(&bcm6858_offload_lock);
}

static int bcm6858_do_alloc_pktgen_buf(u32 port_id, u32 len, u32 *fpm_idx_out,
				       void **va_out)
{
	struct bcm6858_xrdp_priv *priv;
	u32 raw_tok, fpm_idx;
	size_t fpm_off;

	if (!fpm_idx_out || !va_out || len < 60U || len > 1514U)
		return -EINVAL;

	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (!priv || !priv->fpm_tx_ready || !priv->fpm || !priv->fpm_pool) {
		mutex_unlock(&bcm6858_offload_lock);
		return -ENODEV;
	}
	raw_tok = readl_relaxed(priv->fpm + BCM6858_FPM_ALLOC_POOL2);
	if (!(raw_tok & BIT(31))) {
		mutex_unlock(&bcm6858_offload_lock);
		return -ENOMEM;
	}
	fpm_idx = (raw_tok >> 12) & 0x1ffffU;
	fpm_off = (size_t)fpm_idx * BCM6858_FPM_CHUNK_SIZE;
	if (fpm_off + 2048U > priv->fpm_size) {
		bcm6858_fpm_free_token(priv, fpm_idx, len);
		mutex_unlock(&bcm6858_offload_lock);
		return -ERANGE;
	}
	*fpm_idx_out = fpm_idx;
	*va_out = (u8 *)priv->fpm_pool + fpm_off;
	mutex_unlock(&bcm6858_offload_lock);
	return 0;
}

static void bcm6858_do_free_pktgen_buf(u32 fpm_idx, u32 len)
{
	struct bcm6858_xrdp_priv *priv;

	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (priv && priv->fpm)
		bcm6858_fpm_free_token(priv, fpm_idx, len);
	mutex_unlock(&bcm6858_offload_lock);
}

static u32 bcm6858_do_read_umac_tx_pkts(u32 port_id)
{
	struct bcm6858_xrdp_priv *priv;
	u32 val = 0;

	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (priv) {
		if (port_id == BCM6858_PORT_PON && priv->wan_bbh)
			val = readl_relaxed(priv->wan_bbh + BCM6858_BBH_TX_DBG_SRAMPKT) +
			      readl_relaxed(priv->wan_bbh + BCM6858_BBH_TX_DBG_DDRPKT);
		else if (port_id < BCM6858_MAX_LPORT_PORTS)
			val = bcm6858_lport_read_tx_pkts(priv, port_id);
	}
	mutex_unlock(&bcm6858_offload_lock);
	return val;
}

static void bcm6858_do_sync_host_tx_cnt(u8 out_cnt[7])
{
	struct bcm6858_xrdp_priv *priv;
	u32 i;

	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (priv && priv->rnr_mem0) {
		spin_lock_bh(&priv->tx_lock);
		for (i = 0; i < BCM6858_MAX_PORTS; i++) {
			if (priv->tx_core1_active && priv->tx_c1_mem)
				out_cnt[i] = readb_relaxed(priv->tx_c1_mem + 0x0080U + i);
			else
				out_cnt[i] = readb_relaxed(priv->rnr_mem0 +
							   BCM6858_BBH_HOST_TX_CNT + i);
		}
		spin_unlock_bh(&priv->tx_lock);
	}
	mutex_unlock(&bcm6858_offload_lock);
}

static void bcm6858_do_pktgen_tx_quiesce(bool quiesce)
{
	struct bcm6858_xrdp_priv *priv;
	u32 i;

	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (!priv) {
		mutex_unlock(&bcm6858_offload_lock);
		return;
	}
	spin_lock_bh(&priv->tx_lock);
	WRITE_ONCE(priv->tx_pktgen_quiesced, quiesce);
	spin_unlock_bh(&priv->tx_lock);

	for (i = 0; i < BCM6858_MAX_PORTS; i++) {
		if (!priv->ports[i] || !priv->ports[i]->ndev)
			continue;
		if (quiesce)
			netif_stop_queue(priv->ports[i]->ndev);
		else if (READ_ONCE(priv->ports[i]->opened))
			netif_wake_queue(priv->ports[i]->ndev);
	}
	mutex_unlock(&bcm6858_offload_lock);
}

static void bcm6858_do_resync_host_tx_cnt(u8 out_cnt[7])
{
	struct bcm6858_xrdp_priv *priv;
	u32 i;

	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (priv && priv->rnr_mem0) {
		spin_lock_bh(&priv->tx_lock);
		for (i = 0; i < BCM6858_MAX_PORTS; i++) {
			bool c1 = priv->tx_core1_active && priv->tx_c1_mem;
			u8 hw = (i == BCM6858_PORT_PON) ?
				(priv->pon_configured ?
				 readb_relaxed((c1 ? priv->tx_c1_mem + BCM6858_C1_WAN_SEQ :
						     priv->rnr_mem0 + BCM6858_BBH_WAN_TX_SEQ) +
					       priv->pon_def_tcont) : 0U) :
				readb_relaxed((c1 ? priv->tx_c1_mem + BCM6858_C1_LAN_SEQ :
						    priv->rnr_mem0 + BCM6858_BBH_TX_SEQ) + i * 8U);
			u8 fp = readb_relaxed((c1 ? priv->tx_c1_mem + 0x0108U :
						    priv->rnr_mem0 + BCM6858_BBH_FP_TX_CNT) + i);
			u8 cnt = (u8)(hw - fp);

			priv->tx_seq[i] = cnt;
			writeb_relaxed(cnt, priv->rnr_mem0 + BCM6858_BBH_HOST_TX_CNT + i);
			if (c1)
				writeb_relaxed(cnt, priv->tx_c1_mem + 0x0080U + i);
			if (out_cnt)
				out_cnt[i] = cnt;
		}
		spin_unlock_bh(&priv->tx_lock);
	}
	mutex_unlock(&bcm6858_offload_lock);
}

static void bcm6858_do_set_tcam_enabled(bool enable)
{
	struct bcm6858_xrdp_priv *priv;

	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (priv && priv->rnr_mem0) {
		spin_lock_bh(&priv->hw_lock);
		if (enable)
			priv->fp_policy_flags |= BCM6858_FP_POLICY_TCAM_EN;
		else
			priv->fp_policy_flags &= ~BCM6858_FP_POLICY_TCAM_EN;
		bcm6858_be32_write(priv->fp_policy_flags,
				   priv->rnr_mem0 + BCM6858_BBH_FP_POLICY_FLAGS);
		wmb();
		spin_unlock_bh(&priv->hw_lock);
	}
	mutex_unlock(&bcm6858_offload_lock);
}

static void bcm6858_do_get_tcam_stats(u32 *hits, u32 *drops, u32 *bypass,
				      u32 *direct, u32 *qos)
{
	struct bcm6858_xrdp_priv *priv;
	unsigned long flags;

	spin_lock_irqsave(&bcm6858_reg_lock, flags);
	priv = g_bcm6858_priv;
	if (hits)
		*hits = (priv && priv->rnr_mem0) ?
			bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_FP_STAT_TCAM_HITS) : 0U;
	if (drops)
		*drops = (priv && priv->rnr_mem0) ?
			 bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_FP_STAT_TCAM_DROP) : 0U;
	if (bypass)
		*bypass = (priv && priv->rnr_mem0) ?
			  bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_FP_STAT_TCAM_BYPASS) : 0U;
	if (direct)
		*direct = (priv && priv->rnr_mem0) ?
			  bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_FP_STAT_TCAM_DIRECT) : 0U;
	if (qos)
		*qos = (priv && priv->rnr_mem0) ?
		       bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_FP_STAT_TCAM_QOS) : 0U;
	spin_unlock_irqrestore(&bcm6858_reg_lock, flags);
}

static u32 bcm6858_do_get_tcam_rule_hits(u16 slot)
{
	struct bcm6858_xrdp_priv *priv;
	unsigned long flags;
	u32 val = 0;

	if (slot >= BCM6858_TCAM_RULE_HIT_SLOTS)
		return 0;
	spin_lock_irqsave(&bcm6858_reg_lock, flags);
	priv = g_bcm6858_priv;
	if (priv && priv->rnr_mem0)
		val = bcm6858_be32_read(priv->rnr_mem0 +
					BCM6858_BBH_FP_TCAM_RULE_HITS +
					(u32)slot * 4U);
	spin_unlock_irqrestore(&bcm6858_reg_lock, flags);
	return val;
}

static void bcm6858_do_clear_tcam_rule_hits(u16 slot, bool all)
{
	struct bcm6858_xrdp_priv *priv;
	u32 i;

	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (priv && priv->rnr_mem0) {
		if (all) {
			for (i = 0; i < BCM6858_TCAM_RULE_HIT_SLOTS; i++)
				writel_relaxed(0U, priv->rnr_mem0 +
					       BCM6858_BBH_FP_TCAM_RULE_HITS + i * 4U);
		} else if (slot < BCM6858_TCAM_RULE_HIT_SLOTS) {
			writel_relaxed(0U, priv->rnr_mem0 +
				       BCM6858_BBH_FP_TCAM_RULE_HITS +
				       (u32)slot * 4U);
		}
		wmb();
	}
	mutex_unlock(&bcm6858_offload_lock);
}

/* ------------------------------------------------------------------
 * PON WAN Backend Hooks (WAN BBH @ 0x80170000 / 0x80172000)
 * ------------------------------------------------------------------ */

static int bcm6858_do_register_pon_ops(const struct bcm6856_xrdp_pon_ops *ops)
{
	const struct bcm6856_xrdp_pon_ops *cur;
	int ret = 0;

	if (!ops)
		return -EINVAL;
	mutex_lock(&bcm6858_pon_ops_lock);
	cur = rcu_dereference_protected(bcm6858_pon_ops,
					lockdep_is_held(&bcm6858_pon_ops_lock));
	if (cur && cur != ops)
		ret = -EBUSY;
	else
		rcu_assign_pointer(bcm6858_pon_ops, ops);
	mutex_unlock(&bcm6858_pon_ops_lock);
	return ret;
}

static void bcm6858_do_unregister_pon_ops(void)
{
	bool removed = false;

	mutex_lock(&bcm6858_pon_ops_lock);
	if (rcu_dereference_protected(bcm6858_pon_ops,
				      lockdep_is_held(&bcm6858_pon_ops_lock))) {
		RCU_INIT_POINTER(bcm6858_pon_ops, NULL);
		removed = true;
	}
	mutex_unlock(&bcm6858_pon_ops_lock);
	if (removed)
		synchronize_rcu();
}

static int bcm6858_do_pon_configure(enum bcm6856_xrdp_pon_mode mode, bool enable)
{
	struct bcm6858_xrdp_priv *priv;
	void __iomem *txw, *rxw, *disp, *dma0;
	bool is_epon;
	u32 tx_mactype = 0, rx_macmode = 0, vq_en, i;

	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (!priv || !priv->wan_bbh || !priv->xrdp) {
		mutex_unlock(&bcm6858_offload_lock);
		return -ENODEV;
	}

	txw = priv->wan_bbh;
	rxw = priv->wan_bbh + 0x2000U;
	disp = priv->xrdp + BCM6858_XRDP_DSPTCHR;
	dma0 = priv->xrdp + BCM6858_XRDP_DMA(0);

	if (!enable) {
		writel_relaxed(0U, rxw + BCM6858_BBH_RX_ENABLE);
		vq_en = readl_relaxed(disp + BCM6858_DSPTCHR_VQ_EN);
		writel_relaxed(vq_en & ~BIT(BCM6858_WAN_BBH_ID),
			       disp + BCM6858_DSPTCHR_VQ_EN);
		wmb();
		mutex_lock(&priv->state_lock);
		priv->pon_configured = false;
		priv->pon_tx_en = false;
		priv->pon_mode = BCM6856_XRDP_PON_NONE;
		if (priv->rnr_mem0) {
			writeb_relaxed(0U, priv->rnr_mem0 + BCM6858_BBH_PON_TX_CFG + 3U);
			wmb();
			spin_lock_bh(&priv->tx_lock);
			if (priv->tx_core1_active)
				bcm6858_pon_sync_c1_cfg_locked(priv);
			spin_unlock_bh(&priv->tx_lock);
		}
		bcm6858_rx_engine_update_locked(priv);
		mutex_unlock(&priv->state_lock);
		mutex_unlock(&bcm6858_offload_lock);
		return 0;
	}

	switch (mode) {
	case BCM6856_XRDP_PON_GPON:
		tx_mactype = 1U;
		rx_macmode = 0U; /* bit0=is_epon(0), bit1=is_10g(0) */
		is_epon = false;
		break;
	case BCM6856_XRDP_PON_XGPON:
		tx_mactype = 2U;
		rx_macmode = 2U; /* bit0=is_epon(0), bit1=is_10g(1) */
		is_epon = false;
		break;
	case BCM6856_XRDP_PON_EPON1G:
		tx_mactype = 3U;
		rx_macmode = 1U; /* bit0=is_epon(1), bit1=is_10g(0) */
		is_epon = true;
		break;
	case BCM6856_XRDP_PON_EPON10G:
		tx_mactype = 4U; /* XEPON (verified against stock rdpa.ko) */
		rx_macmode = 3U; /* bit0=is_epon(1), bit1=is_10g(1) */
		is_epon = true;
		break;
	default:
		mutex_unlock(&bcm6858_offload_lock);
		return -EINVAL;
	}

	/*
	 * Lockstep soft-reset BBH_TX_WAN (0x80170000) + DMA0 (0x82d2c800,
	 * PON WAN DDR/FPM TX only). Omit TXRSTCMD bit 3 (sdmaptrrst) so
	 * BBH_TX_WAN stays aligned with SDMA0[4] TX while leaving SDMA0[4] RX
	 * and BBH_RX_WAN's 16 DSPTCHR VIQ 8 credits untouched.
	 */
	mutex_lock(&priv->state_lock);
	spin_lock_bh(&priv->hw_lock);
	spin_lock(&priv->tx_lock);

	writel_relaxed(0U, rxw + BCM6858_BBH_RX_ENABLE);
	wmb();
	udelay(10);
	writel_relaxed(0x00007ff7U, txw + BCM6858_BBH_TX_TXRSTCMD);
	writel_relaxed(0x0000ffffU, dma0 + BCM6858_DMA_PTRRST);
	wmb();
	udelay(10);
	writel_relaxed(0U, txw + BCM6858_BBH_TX_TXRSTCMD);
	writel_relaxed(0U, dma0 + BCM6858_DMA_PTRRST);
	wmb();

	/* BBH_TX_WAN uses DMA0/SDMA0 slot 4; rnr0=Core 0 (@0x1a00), rnr1=Core 1 (@0x0300) */
	{
		bool to_c1 = READ_ONCE(priv->tx_core1_active);
		u32 dfifo;

		writel_relaxed(tx_mactype, txw + BCM6858_BBH_TX_MACTYPE);
		writel_relaxed(((u32)BCM6858_BB_ID_FPM << 24) |
			       ((u32)BCM6858_BB_ID_SBPM << 16) |
			       ((u32)BCM6858_BB_ID_SDMA0 << 8) |
			       BCM6858_BB_ID_DMA0,
			       txw + BCM6858_BBH_TX_BBCFG_1);
		writel_relaxed(((to_c1 ? 1U : 0U) << 16) | (1U << 8) | 0U,
			       txw + BCM6858_BBH_TX_BBCFG_2);
		writel_relaxed(0x20200001U, txw + BCM6858_BBH_TX_DDR_CFG);
		writel_relaxed(0x03470346U, txw + BCM6858_BBH_TX_RNRCFG_1(0));
		writel_relaxed(BCM6858_C1_RNRCFG1_SCRATCH,
			       txw + BCM6858_BBH_TX_RNRCFG_1(1));
		writel_relaxed(0x000f0340U, txw + BCM6858_BBH_TX_RNRCFG_2(0));
		writel_relaxed((0x0fU << 16) | BCM6858_C1_WAN_SEQ_QWORD,
			       txw + BCM6858_BBH_TX_RNRCFG_2(1));
		writel_relaxed(is_epon ? 0x010c0780U : 0x000c0780U,
			       txw + BCM6858_BBH_TX_DMACFG);
		writel_relaxed(is_epon ? 0x01080780U : 0x00080780U,
			       txw + BCM6858_BBH_TX_SDMACFG);
		/* Preserve max OTF SBPM GET_NEXT credits (0x0c << 8) | default 0x2 */
		writel_relaxed(0x00000c02U, txw + BCM6858_BBH_TX_SBPMCFG);
		dfifo = readl_relaxed(txw + BCM6858_BBH_TX_DFIFOCTRL);
		if (!dfifo)
			writel_relaxed(0x1805fcbfU, txw + BCM6858_BBH_TX_DFIFOCTRL);
		writel_relaxed(1U, txw + BCM6858_BBH_TX_ARB_CFG);
		writel_relaxed(0U, txw + 0x044U); /* BBROUTE = 0 */
		writel_relaxed(0U, txw + 0x0b8U); /* CLK_GATE_CNTRL = 0 */
		writel_relaxed(0U, txw + 0x740U); /* Debug SRAM mux = 0 (never hijack REQ SRAM) */
		writel_relaxed(0U, txw + 0x744U);
		if (priv->fpm_phys) {
			writel_relaxed(lower_32_bits(priv->fpm_phys),
				       txw + BCM6858_BBH_TX_DDRTMBASEL0);
			writel_relaxed(lower_32_bits(priv->fpm_phys),
				       txw + BCM6858_BBH_TX_DDRTMBASEL1);
			writel_relaxed(upper_32_bits(priv->fpm_phys),
				       txw + BCM6858_BBH_TX_DDRTMBASEH0);
			writel_relaxed(upper_32_bits(priv->fpm_phys),
				       txw + BCM6858_BBH_TX_DDRTMBASEH1);
		}
		for (i = 0; i < 20U; i++) {
			u32 q0 = i * 2U;
			u32 q1 = q0 + 1U;
			u32 b0 = 0, b1 = 0, s0 = 0, s1 = 0;

			if (mode == BCM6856_XRDP_PON_EPON10G) {
				/* Stock g_xepon_pd_fifo_size: 16 queues x 20 PDs (size-1=19) = 320 <= 512 */
				if (q0 < 16U) {
					b0 = q0 * 20U;
					s0 = 19U;
				} else {
					b0 = 320U;
				}
				if (q1 < 16U) {
					b1 = q1 * 20U;
					s1 = 19U;
				} else {
					b1 = 320U;
				}
			} else if (mode == BCM6856_XRDP_PON_EPON1G) {
				if (q0 < 16U) {
					b0 = q0 * 6U;
					s0 = 5U;
				} else {
					b0 = 96U;
				}
				if (q1 < 16U) {
					b1 = q1 * 6U;
					s1 = 5U;
				} else {
					b1 = 96U;
				}
			} else {
				/* GPON / XG-PON1: 40 T-CONTs x 6 PDs (size-1=5) = 240 <= 512 */
				b0 = q0 * 6U;
				s0 = 5U;
				b1 = q1 * 6U;
				s1 = 5U;
			}
			writel_relaxed(to_c1 ? 0x3U : 0U,
				       txw + BCM6858_BBH_TX_Q2RNR + 4U * i);
			writel_relaxed((b1 << 16) | b0,
				       txw + BCM6858_BBH_TX_WAN_PDBASE + 4U * i);
			writel_relaxed((s1 << 16) | s0,
				       txw + BCM6858_BBH_TX_WAN_PDSIZE + 4U * i);
			writel_relaxed(0U,
				       txw + BCM6858_BBH_TX_WAN_PDWKUPH + 4U * i);
			writel_relaxed(0x0fff0fffU,
				       txw + BCM6858_BBH_TX_WAN_PD_BYTE_TH + 4U * i);
		}
		writel_relaxed(0U, txw + BCM6858_BBH_TX_WAN_PD_BYTE_TH_EN);
		writel_relaxed(1U, txw + BCM6858_BBH_TX_WAN_PDEMPTY);
		/* Point EPON STS & MSG Runner egress writebacks to dedicated scratch + unused task 0x0f */
		writel_relaxed(BCM6858_C0_WAN_STS_TCONT_QWORD,
			       txw + BCM6858_BBH_TX_WAN_STSRNRCFG_1(0));
		writel_relaxed(BCM6858_C1_WAN_STS_TCONT_QWORD,
			       txw + BCM6858_BBH_TX_WAN_STSRNRCFG_1(1));
		writel_relaxed((0x0fU << 16) | BCM6858_C0_WAN_STS_PTR_QWORD,
			       txw + BCM6858_BBH_TX_WAN_STSRNRCFG_2(0));
		writel_relaxed((0x0fU << 16) | BCM6858_C1_WAN_STS_PTR_QWORD,
			       txw + BCM6858_BBH_TX_WAN_STSRNRCFG_2(1));
		writel_relaxed(BCM6858_C0_WAN_MSG_TCONT_QWORD,
			       txw + BCM6858_BBH_TX_WAN_MSGRNRCFG_1(0));
		writel_relaxed(BCM6858_C1_WAN_MSG_TCONT_QWORD,
			       txw + BCM6858_BBH_TX_WAN_MSGRNRCFG_1(1));
		writel_relaxed((0x0fU << 16) | BCM6858_C0_WAN_MSG_PTR_QWORD,
			       txw + BCM6858_BBH_TX_WAN_MSGRNRCFG_2(0));
		writel_relaxed((0x0fU << 16) | BCM6858_C1_WAN_MSG_PTR_QWORD,
			       txw + BCM6858_BBH_TX_WAN_MSGRNRCFG_2(1));
		/* EPNCFG (+0x350): bit3=ADDCRC(1) adds 4B FCS to EPON STS length */
		writel_relaxed(is_epon ? BIT(3) : 0U,
			       txw + BCM6858_BBH_TX_WAN_EPNCFG);
		writel_relaxed(0U, txw + BCM6858_BBH_TX_WAN_TS);
		/* Seed clean default Ethernet FLOW2PORT table (flows 0..255) */
		for (i = 0; i < 256U; i++)
			writel_relaxed(BIT(26) | (i << 18) | BIT(16),
				       txw + BCM6858_BBH_TX_WAN_FLOW2PORT);
	}

	/* BBH_RX_WAN uses SDMA0 slot 4 + DSPTCHR VIQ 8 */
	writel_relaxed(((u32)BCM6858_BB_ID_SBPM << 16) |
		       ((u32)BCM6858_BB_ID_DISPATCHER << 8) |
		       BCM6858_BB_ID_SDMA0,
		       rxw + BCM6858_BBH_RX_BBCFG);
	writel_relaxed((BCM6858_WAN_BBH_ID << 8) | BCM6858_WAN_BBH_ID,
		       rxw + BCM6858_BBH_RX_DISPVIQ);
	writel_relaxed(0U, rxw + 0x008U);
	writel_relaxed(0U, rxw + 0x00cU);
	writel_relaxed(0U, rxw + 0x010U);
	writel_relaxed(0U, rxw + 0x014U);
	writel_relaxed(0U, rxw + 0x018U);
	writel_relaxed(0x0000U, rxw + BCM6858_BBH_RX_SDMAADDR);
	writel_relaxed(0x2020U, rxw + BCM6858_BBH_RX_SDMACFG);
	writel_relaxed(0x40404040U, rxw + BCM6858_BBH_RX_MINPKT0);
	writel_relaxed(((u32)BCM6858_PON_MAX_MTU << 16) | BCM6858_PON_MAX_MTU,
		       rxw + BCM6858_BBH_RX_MAXPKT0);
	writel_relaxed(((u32)BCM6858_PON_MAX_MTU << 16) | BCM6858_PON_MAX_MTU,
		       rxw + BCM6858_BBH_RX_MAXPKT1);
	writel_relaxed(BCM6858_BBH_RX_HDR_OFF, rxw + BCM6858_BBH_RX_SOPOFFSET);
	writel_relaxed(0U, rxw + BCM6858_BBH_RX_FLOWCTRL);
	writel_relaxed(0U, rxw + BCM6858_BBH_RX_CRCOMITDIS);
	writel_relaxed(0U, rxw + 0x040U);
	writel_relaxed(0xffU, rxw + 0x044U);
	writel_relaxed(0U, rxw + 0x048U);
	writel_relaxed(0U, rxw + 0x050U);
	writel_relaxed(0U, rxw + 0x054U);
	writel_relaxed(0U, rxw + 0x058U);
	writel_relaxed(0U, rxw + 0x05cU);
	writel_relaxed(rx_macmode, rxw + BCM6858_BBH_RX_MACMODE);
	writel_relaxed(0x0fU, rxw + BCM6858_BBH_RX_SBPMCFG);
	writel_relaxed(0U, rxw + 0x074U);
	writel_relaxed(0U, rxw + 0x078U);

	vq_en = readl_relaxed(disp + BCM6858_DSPTCHR_VQ_EN);
	writel_relaxed(vq_en | BIT(BCM6858_WAN_BBH_ID),
		       disp + BCM6858_DSPTCHR_VQ_EN);
	writel_relaxed(0x3U, rxw + BCM6858_BBH_RX_ENABLE);
	wmb();

	priv->pon_mode = mode;
	priv->pon_configured = true;
	if (priv->rnr_mem0) {
		/*
		 * BBH_TX_WAN's internal hardware per-queue RNR completion
		 * sequence counter is NOT cleared by TXRSTCMD (0x7ff7).
		 * Preserve hw_seq and align HOST_TX_CNT = hw_seq, FP_TX_CNT = 0
		 * so (hcnt + fpcnt) - hw_seq == 0 across mode switches and
		 * never falsely trips in_flight >= 4 (-EBUSY).
		 */
		for (i = 0; i < BCM6858_PON_MAX_TCONTS; i++) {
			u8 hw_seq = (priv->tx_core1_active && priv->tx_c1_mem) ?
				    readb_relaxed(priv->tx_c1_mem +
						  BCM6858_C1_WAN_SEQ + i) :
				    readb_relaxed(priv->rnr_mem0 +
						  BCM6858_BBH_WAN_TX_SEQ + i);

			writeb_relaxed(hw_seq, priv->rnr_mem0 +
				       BCM6858_BBH_WAN_TX_SEQ + i);
			writeb_relaxed(hw_seq, priv->rnr_mem0 +
				       BCM6858_BBH_WAN_HOST_TX_CNT + i);
			writeb_relaxed(0U, priv->rnr_mem0 +
				       BCM6858_BBH_WAN_FP_TX_CNT + i);
		}
		writeb_relaxed((u8)mode, priv->rnr_mem0 + BCM6858_BBH_PON_TX_CFG + 3U);
		wmb();
		if (priv->tx_core1_active)
			bcm6858_pon_sync_c1_cfg_locked(priv);
	}
	spin_unlock(&priv->tx_lock);
	spin_unlock_bh(&priv->hw_lock);
	bcm6858_rx_engine_update_locked(priv);
	mutex_unlock(&priv->state_lock);

	mutex_unlock(&bcm6858_offload_lock);
	return 0;
}

static int bcm6858_do_pon_set_link(bool up, u32 speed_mbps)
{
	struct bcm6858_xrdp_priv *priv;
	struct bcm6858_port *port;

	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (!priv || !priv->ports[BCM6858_PORT_PON]) {
		mutex_unlock(&bcm6858_offload_lock);
		return -ENODEV;
	}
	port = priv->ports[BCM6858_PORT_PON];
	port->link = up ? 1 : 0;
	port->speed = up ? (int)speed_mbps : SPEED_UNKNOWN;
	port->duplex = up ? DUPLEX_FULL : DUPLEX_UNKNOWN;
	priv->pon_tx_en = up;
	if (priv->rnr_mem0) {
		writeb_relaxed(up ? 1U : 0U,
			       priv->rnr_mem0 + BCM6858_BBH_PON_TX_CFG + 7U);
		spin_lock_bh(&priv->tx_lock);
		if (priv->tx_core1_active && priv->tx_c1_mem)
			writeb_relaxed(up ? 1U : 0U,
				       priv->tx_c1_mem + BCM6858_C1_PON_CFG + 7U);
		spin_unlock_bh(&priv->tx_lock);
	}
	if (up)
		netif_carrier_on(port->ndev);
	else
		netif_carrier_off(port->ndev);
	mutex_unlock(&bcm6858_offload_lock);
	return 0;
}

static int bcm6858_do_pon_cfg_flow(u8 wan_flow, u16 gem_port_id, u8 tcont_q,
				   bool is_omci, bool enc_en, bool enable)
{
	struct bcm6858_xrdp_priv *priv;

	if (enable && tcont_q >= BCM6858_PON_MAX_TCONTS)
		return -EINVAL;
	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (!priv || !priv->wan_bbh) {
		mutex_unlock(&bcm6858_offload_lock);
		return -ENODEV;
	}
	if (priv->wan_bbh) {
		/*
		 * Program BBH_TX_WAN FLOW2PORT (+0x354) per stock rdpa.ko:
		 *   bits[15:0]  = GEM port (0 for EPON)
		 *   bit 16      = enable/valid
		 *   bit 17      = encryption enable (GPON/XGPON)
		 *   bits[25:18] = wan_flow (0..255)
		 *   bit 26      = write strobe (1)
		 */
		u32 f2p = BIT(26) | ((u32)wan_flow << 18) |
			  (enc_en ? BIT(17) : 0U) |
			  (enable ? BIT(16) : 0U) |
			  ((u32)gem_port_id & 0xfffU);

		writel_relaxed(f2p, priv->wan_bbh + BCM6858_BBH_TX_WAN_FLOW2PORT);
	}
	if (priv->rnr_mem0) {
		/* RX_FLOW_TABLE byte 0: bits[7:3]=src_port (6=pon0), bit1=exception (OMCI) */
		u8 entry = enable ?
			   (u8)((BCM6858_PORT_PON << 3) | (is_omci ? BIT(1) : 0U)) :
			   0U;

		writeb_relaxed(entry, priv->rnr_mem0 + BCM6858_BBH_RX_FLOW_TABLE +
			       (u32)wan_flow * 2U);
		writeb_relaxed(0U, priv->rnr_mem0 + BCM6858_BBH_RX_FLOW_TABLE +
			       (u32)wan_flow * 2U + 1U);
		if (enable && is_omci) {
			priv->pon_omci_flow = wan_flow;
			priv->pon_omci_tcont = tcont_q;
			writeb_relaxed(wan_flow,
				       priv->rnr_mem0 + BCM6858_BBH_PON_TX_CFG + 2U);
			writeb_relaxed(tcont_q,
				       priv->rnr_mem0 + BCM6858_BBH_PON_TX_CFG + 5U);
			spin_lock_bh(&priv->tx_lock);
			if (priv->tx_core1_active && priv->tx_c1_mem) {
				writeb_relaxed(wan_flow,
					       priv->tx_c1_mem + BCM6858_C1_PON_CFG + 2U);
				writeb_relaxed(tcont_q,
					       priv->tx_c1_mem + BCM6858_C1_PON_CFG + 5U);
			}
			spin_unlock_bh(&priv->tx_lock);
		}
		wmb();
	}
	mutex_unlock(&bcm6858_offload_lock);
	return 0;
}

static int bcm6858_do_pon_set_default_tx(u8 wan_flow, u8 tcont_q)
{
	struct bcm6858_xrdp_priv *priv;

	if (tcont_q >= BCM6858_PON_MAX_TCONTS)
		return -EINVAL;
	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (!priv) {
		mutex_unlock(&bcm6858_offload_lock);
		return -ENODEV;
	}
	priv->pon_def_flow = wan_flow;
	priv->pon_def_tcont = tcont_q;
	if (priv->ipc_ddr_va) {
		put_unaligned_be32(((u32)wan_flow << 8) | tcont_q,
				   (u8 *)priv->ipc_ddr_va + 0xb410U);
		dma_wmb();
	}
	if (priv->rnr_mem0) {
		writeb_relaxed(wan_flow, priv->rnr_mem0 + BCM6858_BBH_PON_TX_CFG + 0U);
		writeb_relaxed(tcont_q, priv->rnr_mem0 + BCM6858_BBH_PON_TX_CFG + 1U);
		spin_lock_bh(&priv->tx_lock);
		if (priv->tx_core1_active && priv->tx_c1_mem) {
			writeb_relaxed(wan_flow,
				       priv->tx_c1_mem + BCM6858_C1_PON_CFG + 0U);
			writeb_relaxed(tcont_q,
				       priv->tx_c1_mem + BCM6858_C1_PON_CFG + 1U);
		}
		spin_unlock_bh(&priv->tx_lock);
		wmb();
	}
	mutex_unlock(&bcm6858_offload_lock);
	return 0;
}

static int bcm6858_do_pon_flush_tcont(u8 tcont_q)
{
	struct bcm6858_xrdp_priv *priv;

	if (tcont_q >= BCM6858_PON_MAX_TCONTS)
		return -EINVAL;
	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (!priv || !priv->wan_bbh) {
		mutex_unlock(&bcm6858_offload_lock);
		return -ENODEV;
	}
	/*
	 * BCM68580 BBH_TX_WAN does not implement BCM68560's +0x364 per-TCONT
	 * flush register (verified against stock rdpa.ko BBH_TX_WAN layout).
	 */
	mutex_unlock(&bcm6858_offload_lock);
	return 0;
}

static bool bcm6858_pon_q7_can_enqueue_locked(struct bcm6858_xrdp_priv *priv,
					      u8 tcont_q)
{
	u8 hw_seq, hcnt, fpcnt, in_flight;
	u32 q7_wan_pend = 0;

	if (priv->tx_core1_active && priv->tx_c1_mem) {
		u32 prev_idx = (priv->tx_c1_prod[7] - 1U) & 31U;
		void __iomem *prev = priv->tx_c1_mem + 0x0800U +
				     (7U << 9) + (prev_idx << 4);

		hw_seq = readb_relaxed(priv->tx_c1_mem + BCM6858_C1_WAN_SEQ + tcont_q);
		hcnt = readb_relaxed(priv->tx_c1_mem + BCM6858_C1_WAN_HOST_CNT + tcont_q);
		fpcnt = readb_relaxed(priv->tx_c1_mem + BCM6858_C1_WAN_FP_CNT + tcont_q);
		in_flight = (u8)((hcnt + fpcnt) - hw_seq);
		if (unlikely(bcm6858_be32_read(prev + 0x00U) != 0U)) {
			u32 j;

			for (j = 0; j < 32U; j++) {
				void __iomem *sl = priv->tx_c1_mem + 0x0800U +
						   (7U << 9) + (j << 4);

				if (bcm6858_be32_read(sl + 0x00U) != 0U &&
				    (bcm6858_be32_read(sl + 0x04U) & 0x3fU) ==
				     BCM6858_BB_ID_TX_PON_ETH_PD)
					q7_wan_pend++;
			}
		}
		/*
		 * Never let a stalled WAN TX push Core 1 Q7 past in_flight=4
		 * (Core 1 blocks Q7 at in_flight >= 5), preventing HOL blocking
		 * of LAN ARP/ICMP/SSH control traffic on Q7.
		 */
		if (in_flight < 128U && ((u32)in_flight + q7_wan_pend) >= 4U)
			return false;
	}
	return true;
}

static int bcm6858_do_pon_xmit_raw(const u8 *data, u32 len,
				   u8 wan_flow, u8 tcont_q)
{
	struct bcm6858_xrdp_priv *priv;
	unsigned long flags;
	u16 first_bn = 0, last_bn = 0;
	u8 nblk = 0;
	u32 slot_idx, egress;
	void __iomem *slot;
	int ret;

	if (!data || !len || len > BCM6858_MAX_FRAME ||
	    tcont_q >= BCM6858_PON_MAX_TCONTS)
		return -EINVAL;

	spin_lock_irqsave(&bcm6858_reg_lock, flags);
	priv = g_bcm6858_priv;
	spin_unlock_irqrestore(&bcm6858_reg_lock, flags);
	if (!priv || !priv->fw_loaded || !priv->rnr_mem0)
		return -ENODEV;

	egress = BCM6858_BB_ID_TX_PON_ETH_PD | ((u32)tcont_q << 6);

	/* Primary path: lock-free FPM Pool 2 DDR TX (matches bcm6856_do_pon_xmit_raw) */
	if (likely(READ_ONCE(priv->fpm_tx_ready) && priv->fpm && priv->fpm_pool)) {
		u32 raw_tok = readl_relaxed(priv->fpm + BCM6858_FPM_ALLOC_POOL2);

		if (likely(raw_tok & BIT(31))) {
			u32 fpm_idx = (raw_tok >> 12) & 0x1ffffU;
			size_t fpm_off = (size_t)fpm_idx * BCM6858_FPM_CHUNK_SIZE;

			if (likely(fpm_off + 2048U <= priv->fpm_size)) {
				u8 *fpm_dst = (u8 *)priv->fpm_pool + fpm_off;

				memcpy(fpm_dst, data, len);
				dma_wmb();

				spin_lock_bh(&priv->tx_lock);
				if (!bcm6858_pon_q7_can_enqueue_locked(priv, tcont_q)) {
					if (priv->tx_core1_active && priv->tx_c1_wakeup)
						writel_relaxed(0U, priv->tx_c1_wakeup);
					spin_unlock_bh(&priv->tx_lock);
					bcm6858_fpm_free_token(priv, fpm_idx, len);
					return -EBUSY;
				}
				if (priv->tx_core1_active && priv->tx_c1_mem &&
				    priv->tx_c1_wakeup) {
					u32 sidx = priv->tx_c1_prod[7] & 31U;

					slot = priv->tx_c1_mem + 0x0800U +
					       (7U << 9) + (sidx << 4);
					if (bcm6858_be32_read(slot + 0x00U) != 0U) {
						spin_unlock_bh(&priv->tx_lock);
						bcm6858_fpm_free_token(priv, fpm_idx, len);
						return -EBUSY;
					}
					bcm6858_be32_write(egress, slot + 0x04U);
					bcm6858_be32_write((u32)wan_flow << 18,
							   slot + 0x08U);
					bcm6858_be32_write(fpm_idx, slot + 0x0cU);
					dma_wmb();
					bcm6858_be32_write(BIT(31) | (len & 0x3fffU),
							   slot + 0x00U);
					priv->tx_c1_prod[7] = (sidx + 1U) & 31U;
					priv->fpm_tx_pkts++;
					priv->tx_doorbell_pending = 0;
					wmb();
					writel_relaxed(0U, priv->tx_c1_wakeup);
				} else {
					slot_idx = priv->tx_ring_prod &
						   (BCM6858_BBH_HOST_TX_ENTRIES - 1U);
					slot = priv->rnr_mem0 + BCM6858_BBH_HOST_TX_RING +
					       (slot_idx << 4);
					if (bcm6858_be32_read(slot + 0x00U) != 0U) {
						spin_unlock_bh(&priv->tx_lock);
						bcm6858_fpm_free_token(priv, fpm_idx, len);
						return -EBUSY;
					}
					bcm6858_be32_write(egress, slot + 0x04U);
					bcm6858_be32_write((u32)wan_flow << 18,
							   slot + 0x08U);
					bcm6858_be32_write(fpm_idx, slot + 0x0cU);
					dma_wmb();
					bcm6858_be32_write(BIT(31) | (len & 0x3fffU),
							   slot + 0x00U);
					priv->tx_ring_prod++;
					priv->fpm_tx_pkts++;
					priv->tx_doorbell_pending = 0;
					wmb();
					writel_relaxed(1U, priv->rnr_regs0 +
						       BCM6858_RNR_CFG_CPU_WAKEUP);
				}
				spin_unlock_bh(&priv->tx_lock);
				return 0;
			}
			bcm6858_fpm_free_token(priv, fpm_idx, len);
		}
	}

	spin_lock_bh(&priv->hw_lock);
	ret = bcm6858_sbpm_alloc_chain(priv, len, data,
				       &first_bn, &last_bn, &nblk);
	if (ret) {
		spin_unlock_bh(&priv->hw_lock);
		return ret;
	}

	spin_lock(&priv->tx_lock);
	if (!bcm6858_pon_q7_can_enqueue_locked(priv, tcont_q)) {
		if (priv->tx_core1_active && priv->tx_c1_wakeup)
			writel_relaxed(0U, priv->tx_c1_wakeup);
		spin_unlock(&priv->tx_lock);
		bcm6858_sbpm_free(priv, first_bn);
		spin_unlock_bh(&priv->hw_lock);
		return -EBUSY;
	}
	if (priv->tx_core1_active && priv->tx_c1_mem && priv->tx_c1_wakeup) {
		/* Reserve Core 1 Q7 strictly for PON control (OMCI/OAM/MPCP) */
		u32 sidx = priv->tx_c1_prod[7] & 31U;

		slot = priv->tx_c1_mem + 0x0800U + (7U << 9) + (sidx << 4);
		if (bcm6858_be32_read(slot + 0x00U) != 0U) {
			spin_unlock(&priv->tx_lock);
			bcm6858_sbpm_free(priv, first_bn);
			spin_unlock_bh(&priv->hw_lock);
			return -EBUSY;
		}
		bcm6858_be32_write(egress, slot + 0x04U);
		bcm6858_be32_write(BIT(30) | ((u32)wan_flow << 18) |
				   (last_bn & BCM6858_SBPM_BN_MASK),
				   slot + 0x08U);
		bcm6858_be32_write(BIT(30) | (first_bn & BCM6858_SBPM_BN_MASK),
				   slot + 0x0cU);
		dma_wmb();
		bcm6858_be32_write(BIT(31) | ((u32)nblk << 14) | (len & 0x3fffU),
				   slot + 0x00U);
		priv->tx_c1_prod[7] = (sidx + 1U) & 31U;
		priv->tx_doorbell_pending = 0;
		wmb();
		writel_relaxed(0U, priv->tx_c1_wakeup);
	} else {
		slot_idx = priv->tx_ring_prod & (BCM6858_BBH_HOST_TX_ENTRIES - 1U);
		slot = priv->rnr_mem0 + BCM6858_BBH_HOST_TX_RING + (slot_idx << 4);
		if (bcm6858_be32_read(slot + 0x00U) != 0U) {
			spin_unlock(&priv->tx_lock);
			bcm6858_sbpm_free(priv, first_bn);
			spin_unlock_bh(&priv->hw_lock);
			return -EBUSY;
		}
		bcm6858_be32_write(egress, slot + 0x04U);
		bcm6858_be32_write(BIT(30) | ((u32)wan_flow << 18) |
				   (last_bn & BCM6858_SBPM_BN_MASK),
				   slot + 0x08U);
		bcm6858_be32_write(BIT(30) | (first_bn & BCM6858_SBPM_BN_MASK),
				   slot + 0x0cU);
		dma_wmb();
		bcm6858_be32_write(BIT(31) | ((u32)nblk << 14) | (len & 0x3fffU),
				   slot + 0x00U);
		priv->tx_ring_prod++;
		priv->tx_doorbell_pending = 0;
		wmb();
		writel_relaxed(1U, priv->rnr_regs0 + BCM6858_RNR_CFG_CPU_WAKEUP);
	}
	spin_unlock(&priv->tx_lock);
	spin_unlock_bh(&priv->hw_lock);
	return 0;
}

static int bcm6858_do_pon_get_stats(u32 *bbh_rx_in, u32 *bbh_rx_err,
				    u32 *bbh_tx_pkt, u32 *bbh_tx_drop)
{
	struct bcm6858_xrdp_priv *priv;
	void __iomem *txw, *rxw;
	unsigned long flags;

	spin_lock_irqsave(&bcm6858_reg_lock, flags);
	priv = g_bcm6858_priv;
	if (!priv || !priv->wan_bbh) {
		spin_unlock_irqrestore(&bcm6858_reg_lock, flags);
		return -ENODEV;
	}
	txw = priv->wan_bbh;
	rxw = priv->wan_bbh + 0x2000U;
	if (bbh_rx_in)
		*bbh_rx_in = readl_relaxed(rxw + BCM6858_BBH_RX_PM_INPKT);
	if (bbh_rx_err)
		*bbh_rx_err = readl_relaxed(rxw + BCM6858_BBH_RX_PM_CRCERROR) +
			      readl_relaxed(rxw + BCM6858_BBH_RX_PM_TOOSHORT) +
			      readl_relaxed(rxw + BCM6858_BBH_RX_PM_TOOLONG);
	if (bbh_tx_pkt)
		*bbh_tx_pkt = readl_relaxed(txw + BCM6858_BBH_TX_DBG_SRAMPKT) +
			      readl_relaxed(txw + BCM6858_BBH_TX_DBG_DDRPKT);
	if (bbh_tx_drop)
		*bbh_tx_drop = readl_relaxed(txw + BCM6858_BBH_TX_DBG_PDDROP) +
			       readl_relaxed(txw + BCM6858_BBH_TX_DBG_LENERR);
	spin_unlock_irqrestore(&bcm6858_reg_lock, flags);
	return 0;
}

static int bcm6858_do_pon_get_bbh_diag(u32 *tx_ddr_pd, u32 *tx_sram_pd,
				       u32 *tx_flush, u32 *rx_cong,
				       u32 *rx_nosbpm)
{
	struct bcm6858_xrdp_priv *priv;
	void __iomem *txw, *rxw;
	unsigned long flags;

	spin_lock_irqsave(&bcm6858_reg_lock, flags);
	priv = g_bcm6858_priv;
	if (!priv || !priv->wan_bbh) {
		spin_unlock_irqrestore(&bcm6858_reg_lock, flags);
		return -ENODEV;
	}
	txw = priv->wan_bbh;
	rxw = priv->wan_bbh + 0x2000U;
	if (tx_ddr_pd)
		*tx_ddr_pd = readl_relaxed(txw + BCM6858_BBH_TX_DBG_DDRPD);
	if (tx_sram_pd)
		*tx_sram_pd = readl_relaxed(txw + BCM6858_BBH_TX_DBG_SRAMPD);
	if (tx_flush)
		*tx_flush = readl_relaxed(txw + BCM6858_BBH_TX_DBG_FLUSHPKTS);
	if (rx_cong)
		*rx_cong = readl_relaxed(rxw + BCM6858_BBH_RX_PM_DISPCONG);
	if (rx_nosbpm)
		*rx_nosbpm = readl_relaxed(rxw + BCM6858_BBH_RX_PM_NOSBPMSBN);
	spin_unlock_irqrestore(&bcm6858_reg_lock, flags);
	return 0;
}

static void bcm6858_do_pon_add_offload_rx(u64 pkts, u64 bytes)
{
	struct bcm6858_xrdp_priv *priv;
	struct bcm6858_port *port;
	unsigned long flags;

	if (!pkts && !bytes)
		return;
	spin_lock_irqsave(&bcm6858_reg_lock, flags);
	priv = g_bcm6858_priv;
	port = priv ? priv->ports[BCM6858_PORT_PON] : NULL;
	if (port) {
		u64_stats_update_begin(&port->pon_offload_rx_stats.syncp);
		u64_stats_add(&port->pon_offload_rx_stats.packets, pkts);
		u64_stats_add(&port->pon_offload_rx_stats.bytes, bytes);
		u64_stats_update_end(&port->pon_offload_rx_stats.syncp);
	}
	spin_unlock_irqrestore(&bcm6858_reg_lock, flags);
}

static void bcm6858_dpi_tap_rx(struct bcm6858_xrdp_priv *priv, u8 src_port,
			       const u8 *data, u32 len)
{
	u16 et, sp = 0, dp = 0;
	u32 off = ETH_HLEN, ihl, l4_hdr = 0, pay_off, pay_len;
	u8 proto;
	u32 sip, dip;
	bool want = false;
	unsigned long flags;

	if (likely(!READ_ONCE(priv->dpi_c2_active)))
		return;
	if (!data || len < ETH_HLEN + 28U)
		return;

	et = get_unaligned_be16(data + 12);
	if (et == ETH_P_8021Q) {
		if (len < ETH_HLEN + 32U)
			return;
		et = get_unaligned_be16(data + 16);
		off += 4U;
	}
	if (et != ETH_P_IP)
		return;
	ihl = (u32)(data[off] & 0x0fU) * 4U;
	if (ihl < 20U || len < off + ihl + 8U)
		return;
	proto = data[off + 9];
	if (proto != IPPROTO_TCP && proto != IPPROTO_UDP)
		return;

	sip = get_unaligned_be32(data + off + 12U);
	dip = get_unaligned_be32(data + off + 16U);

	if (proto == IPPROTO_UDP) {
		l4_hdr = 8U;
		sp = get_unaligned_be16(data + off + ihl);
		dp = get_unaligned_be16(data + off + ihl + 2U);
		if (sp == 53U || dp == 53U || sp == 443U || dp == 443U ||
		    sp == 3478U || dp == 3478U || (dp >= 6881U && dp <= 6889U) ||
		    ((dip >> 17) == 0x6309U))
			want = true;
	} else {
		if (len < off + ihl + 24U)
			return;
		sp = get_unaligned_be16(data + off + ihl);
		dp = get_unaligned_be16(data + off + ihl + 2U);
		l4_hdr = (u32)((data[off + ihl + 12U] >> 4) & 0x0fU) * 4U;
		if (l4_hdr < 20U || len < off + ihl + l4_hdr + 4U)
			return;
		if (sp == 443U || dp == 443U || sp == 80U || dp == 80U ||
		    sp == 8080U || dp == 8080U || sp == 22U || dp == 22U ||
		    ((dip >> 17) == 0x6309U)) {
			const u8 *p = data + off + ihl + l4_hdr;

			if ((p[0] == 0x16U && p[1] == 0x03U) ||
			    (p[0] == 'G' && p[1] == 'E' && p[2] == 'T') ||
			    (p[0] == 'P' && p[1] == 'O' && p[2] == 'S') ||
			    (p[0] == 'H' && p[1] == 'E' && p[2] == 'A') ||
			    (p[0] == 'C' && p[1] == 'O' && p[2] == 'N') ||
			    (p[0] == 'S' && p[1] == 'S' && p[2] == 'H' && p[3] == '-') ||
			    (p[0] == 0x13U && p[1] == 'B' && p[2] == 'i'))
				want = true;
		}
	}
	if (!want)
		return;

	pay_off = off + ihl + l4_hdr;
	if (len <= pay_off + 3U)
		return;
	pay_len = min_t(u32, len - pay_off, 240U);

	spin_lock_irqsave(&priv->dpi_lock, flags);
	if (priv->dpi_c2_active && priv->dpi_c2_ddr_va &&
	    priv->dpi_c2_mem && priv->dpi_c2_wakeup) {
		u32 prod = priv->dpi_c2_prod;
		u8 *slot = (u8 *)priv->dpi_c2_ddr_va + ((prod & 31U) << 8);

		put_unaligned_be32(((u32)src_port << 24) | ((u32)proto << 16) | pay_len,
				   slot + 0U);
		put_unaligned_be32(sip, slot + 4U);
		put_unaligned_be32(dip, slot + 8U);
		put_unaligned_be16(sp, slot + 12U);
		put_unaligned_be16(dp, slot + 14U);
		if (pay_len > 0U)
			memcpy(slot + 16U, data + pay_off, pay_len);
		if (pay_len < 240U)
			memset(slot + 16U + pay_len, 0, 240U - pay_len);
		dma_wmb();
		priv->dpi_c2_prod = prod + 1U;
		priv->dpi_c2_tapped++;
		bcm6858_be32_write(priv->dpi_c2_prod, priv->dpi_c2_mem + 0x0044U);
		wmb();
		writel_relaxed(0U, priv->dpi_c2_wakeup);
	}
	spin_unlock_irqrestore(&priv->dpi_lock, flags);
}

static void bcm6858_do_set_dpi_core(bool enable, void __iomem *c2_mem,
				    void __iomem *c2_wakeup,
				    void *ddr_va, dma_addr_t ddr_pa)
{
	struct bcm6858_xrdp_priv *priv;
	unsigned long flags;

	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (!priv) {
		mutex_unlock(&bcm6858_offload_lock);
		return;
	}
	spin_lock_irqsave(&priv->dpi_lock, flags);
	if (enable && c2_mem && c2_wakeup && ddr_va) {
		priv->dpi_c2_mem = c2_mem;
		priv->dpi_c2_wakeup = c2_wakeup;
		priv->dpi_c2_ddr_va = ddr_va;
		priv->dpi_c2_ddr_pa = ddr_pa;
		priv->dpi_c2_prod = 0;
		WRITE_ONCE(priv->dpi_c2_active, true);
	} else {
		WRITE_ONCE(priv->dpi_c2_active, false);
		priv->dpi_c2_mem = NULL;
		priv->dpi_c2_wakeup = NULL;
		priv->dpi_c2_ddr_va = NULL;
		priv->dpi_c2_ddr_pa = 0;
	}
	spin_unlock_irqrestore(&priv->dpi_lock, flags);
	mutex_unlock(&bcm6858_offload_lock);
}

static void bcm6858_pon_sync_c1_cfg_locked(struct bcm6858_xrdp_priv *priv)
{
	u32 i;

	if (!priv->rnr_mem0 || !priv->tx_c1_mem)
		return;
	for (i = 0; i < 16U; i += 4U)
		writel_relaxed(readl_relaxed(priv->rnr_mem0 + BCM6858_BBH_PON_TX_CFG + i),
			       priv->tx_c1_mem + BCM6858_C1_PON_CFG + i);
	if (priv->pon_configured) {
		for (i = 0; i < 48U; i += 4U) {
			writel_relaxed(readl_relaxed(priv->rnr_mem0 + BCM6858_BBH_WAN_TX_SEQ + i),
				       priv->tx_c1_mem + BCM6858_C1_WAN_SEQ + i);
			writel_relaxed(readl_relaxed(priv->rnr_mem0 + BCM6858_BBH_WAN_HOST_TX_CNT + i),
				       priv->tx_c1_mem + BCM6858_C1_WAN_HOST_CNT + i);
			writel_relaxed(readl_relaxed(priv->rnr_mem0 + BCM6858_BBH_WAN_FP_TX_CNT + i),
				       priv->tx_c1_mem + BCM6858_C1_WAN_FP_CNT + i);
		}
	}
	wmb();
}

/*
 * Route BBH_TX hardware completion sequence writebacks directly into Core 1's
 * local SRAM (0x03b0 LAN / 0x0300 WAN) via Broadbus Q2RNR=3, or back to Core 0
 * (Q2RNR=0). Eliminates ALL Core 1 -> Core 0 UBUS4 peer-SRAM DMA on BCM68580!
 */
static void bcm6858_bbh_tx_route_rnr_locked(struct bcm6858_xrdp_priv *priv,
					    bool to_core1)
{
	u32 q2rnr = to_core1 ? 0x3U : 0U;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(bcm6858_lan_hw); i++) {
		const struct bcm6858_lan_hw_cfg *hw = &bcm6858_lan_hw[i];
		void __iomem *tx = bcm6858_bbh_tx(priv, hw->bbh);

		writel_relaxed((1U << 8) | 0U, tx + BCM6858_BBH_TX_BBCFG_2);
		writel_relaxed(BCM6858_C1_RNRCFG1_SCRATCH,
			       tx + BCM6858_BBH_TX_RNRCFG_1(1));
		writel_relaxed((0x0fU << 16) | (BCM6858_C1_LAN_SEQ_QWORD + hw->lport),
			       tx + BCM6858_BBH_TX_RNRCFG_2(1));
		writel_relaxed(q2rnr, tx + BCM6858_BBH_TX_Q2RNR);
	}
	if (priv->pon_configured && priv->wan_bbh) {
		void __iomem *txw = priv->wan_bbh;

		writel_relaxed(((to_core1 ? 1U : 0U) << 16) | (1U << 8) | 0U,
			       txw + BCM6858_BBH_TX_BBCFG_2);
		writel_relaxed(BCM6858_C1_RNRCFG1_SCRATCH,
			       txw + BCM6858_BBH_TX_RNRCFG_1(1));
		writel_relaxed((0x0fU << 16) | BCM6858_C1_WAN_SEQ_QWORD,
			       txw + BCM6858_BBH_TX_RNRCFG_2(1));
		writel_relaxed(BCM6858_C1_WAN_STS_TCONT_QWORD,
			       txw + BCM6858_BBH_TX_WAN_STSRNRCFG_1(1));
		writel_relaxed((0x0fU << 16) | BCM6858_C1_WAN_STS_PTR_QWORD,
			       txw + BCM6858_BBH_TX_WAN_STSRNRCFG_2(1));
		for (i = 0; i < 20U; i++)
			writel_relaxed(q2rnr, txw + BCM6858_BBH_TX_Q2RNR + 4U * i);
	}
	wmb();
}

static int bcm6858_do_set_tx_core(bool enable, void __iomem *c1_mem,
				  void __iomem *c1_wakeup)
{
	struct bcm6858_xrdp_priv *priv;
	u32 i;

	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (!priv) {
		mutex_unlock(&bcm6858_offload_lock);
		return -ENODEV;
	}
	spin_lock_bh(&priv->tx_lock);
	if (enable) {
		if (!c1_mem || !c1_wakeup) {
			spin_unlock_bh(&priv->tx_lock);
			mutex_unlock(&bcm6858_offload_lock);
			return -EINVAL;
		}
		priv->tx_c1_mem = c1_mem;
		priv->tx_c1_wakeup = c1_wakeup;
		for (i = 0; i < BCM6858_TX_C1_NUM_QUEUES * 32U * 16U; i += 4U)
			writel_relaxed(0U, (u8 __iomem *)c1_mem + 0x0800U + i);
		memset(priv->tx_c1_prod, 0, sizeof(priv->tx_c1_prod));
		priv->tx_c1_red_cons = 0;
		priv->tx_doorbell_pending = 0;

		/* Drain Core 0 Thread 1 Host TX ring BEFORE seeding Core 1 & switching Q2RNR=3 */
		if (priv->rnr_mem0 && priv->rnr_regs0) {
			u32 wait;

			wmb();
			writel_relaxed(1U, priv->rnr_regs0 + BCM6858_RNR_CFG_CPU_WAKEUP);
			wmb();
			for (wait = 0; wait < 200U; wait++) {
				bool busy = false;

				for (i = 0; i < BCM6858_BBH_HOST_TX_ENTRIES; i++) {
					void __iomem *sl = priv->rnr_mem0 +
							   BCM6858_BBH_HOST_TX_RING +
							   (i << 4);
					if (bcm6858_be32_read(sl + 0x00U) != 0U) {
						busy = true;
						break;
					}
				}
				if (!busy)
					break;
				if ((wait & 15U) == 15U)
					writel_relaxed(1U, priv->rnr_regs0 +
						       BCM6858_RNR_CFG_CPU_WAKEUP);
				udelay(10);
			}
			udelay(30);
		}

		/* Seed Core 1 local seq/counters directly from Core 0 (zero C1->C0 DMA!) */
		if (priv->rnr_mem0) {
			for (i = 0; i < 64U; i += 4U)
				writel_relaxed(readl_relaxed(priv->rnr_mem0 + BCM6858_BBH_TX_SEQ + i),
					       c1_mem + BCM6858_C1_LAN_SEQ + i);
			for (i = 0; i < 8U; i += 4U) {
				writel_relaxed(readl_relaxed(priv->rnr_mem0 + BCM6858_BBH_HOST_TX_CNT + i),
					       c1_mem + 0x0080U + i);
				writel_relaxed(readl_relaxed(priv->rnr_mem0 + BCM6858_BBH_FP_TX_CNT + i),
					       c1_mem + 0x0108U + i);
			}
			writel_relaxed(readl_relaxed(priv->rnr_mem0 + BCM6858_BBH_FP_STAT_FREED),
				       c1_mem + 0x0120U);
			for (i = 0x1110U; i < 0x1120U; i += 4U)
				writel_relaxed(0U, priv->rnr_mem0 + i);
			bcm6858_be32_write(0U, priv->rnr_mem0 + BCM6858_BBH_FP_C1_DB_SEQ);
		}
		writel_relaxed(0U, c1_mem + 0x0100U); /* FP_C1_HEAD[0..3] */
		writel_relaxed(0U, c1_mem + 0x0104U); /* FP_C1_HEAD[4..7] */
		writel_relaxed(0U, c1_mem + 0x0130U); /* FP_C1_DEQ_SEQ */
		writel_relaxed(0U, c1_mem + 0x0134U); /* FP_C1_IN_FREE */
		bcm6858_be32_write(1U, c1_mem + 0x012cU); /* FP_C1_INITED = 1 */
		if (priv->ipc_ddr_va) {
			memset((u8 *)priv->ipc_ddr_va + 0x7000U, 0, 0x2000U);
			dma_wmb();
		}
		bcm6858_pon_sync_c1_cfg_locked(priv);
		bcm6858_bbh_tx_route_rnr_locked(priv, true);
		wmb();
		WRITE_ONCE(priv->tx_core1_active, true);
	} else {
		void __iomem *old_c1 = priv->tx_c1_mem;

		WRITE_ONCE(priv->tx_core1_active, false);
		if (priv->tx_c1_mem && priv->tx_c1_wakeup) {
			u32 q, s, wait;

			wmb();
			writel_relaxed(0U, priv->tx_c1_wakeup);
			wmb();
			for (wait = 0; wait < 200U; wait++) {
				bool busy = false;

				bcm6858_tx_c1_drain_red_locked(priv);
				for (q = 0; q < BCM6858_TX_C1_NUM_QUEUES && !busy; q++) {
					for (s = 0; s < 32U; s++) {
						void __iomem *sl = priv->tx_c1_mem + 0x0800U +
								   (q << 9) + (s << 4);
						if (bcm6858_be32_read(sl + 0x00U) != 0U) {
							busy = true;
							break;
						}
					}
				}
				if (!busy)
					break;
				if ((wait & 15U) == 15U)
					writel_relaxed(0U, priv->tx_c1_wakeup);
				udelay(10);
			}
			bcm6858_tx_c1_drain_red_locked(priv);
			udelay(30);
		}
		bcm6858_bbh_tx_route_rnr_locked(priv, false);
		udelay(20);
		if (old_c1 && priv->rnr_mem0) {
			for (i = 0; i < 64U; i += 4U)
				writel_relaxed(readl_relaxed(old_c1 + BCM6858_C1_LAN_SEQ + i),
					       priv->rnr_mem0 + BCM6858_BBH_TX_SEQ + i);
			for (i = 0; i < 8U; i += 4U) {
				writel_relaxed(readl_relaxed(old_c1 + 0x0080U + i),
					       priv->rnr_mem0 + BCM6858_BBH_HOST_TX_CNT + i);
				writel_relaxed(readl_relaxed(old_c1 + 0x0108U + i),
					       priv->rnr_mem0 + BCM6858_BBH_FP_TX_CNT + i);
			}
			writel_relaxed(readl_relaxed(old_c1 + 0x0120U),
				       priv->rnr_mem0 + BCM6858_BBH_FP_STAT_FREED);
			if (priv->pon_configured) {
				for (i = 0; i < 48U; i += 4U) {
					writel_relaxed(readl_relaxed(old_c1 + BCM6858_C1_WAN_SEQ + i),
						       priv->rnr_mem0 + BCM6858_BBH_WAN_TX_SEQ + i);
					writel_relaxed(readl_relaxed(old_c1 + BCM6858_C1_WAN_HOST_CNT + i),
						       priv->rnr_mem0 + BCM6858_BBH_WAN_HOST_TX_CNT + i);
					writel_relaxed(readl_relaxed(old_c1 + BCM6858_C1_WAN_FP_CNT + i),
						       priv->rnr_mem0 + BCM6858_BBH_WAN_FP_TX_CNT + i);
				}
			}
			wmb();
		}
		priv->tx_c1_mem = NULL;
		priv->tx_c1_wakeup = NULL;
		priv->tx_doorbell_pending = 0;
		if (priv->rnr_mem0) {
			for (i = 0; i < BCM6858_MAX_PORTS; i++)
				priv->tx_seq[i] = readb_relaxed(
					priv->rnr_mem0 + BCM6858_BBH_HOST_TX_CNT + i);
		}
	}
	spin_unlock_bh(&priv->tx_lock);
	mutex_unlock(&bcm6858_offload_lock);
	return 0;
}

static void bcm6858_do_reclaim_tx_core(void __iomem *c1_mem)
{
	struct bcm6858_xrdp_priv *priv;
	u32 q, s, p, i;

	if (!c1_mem)
		return;

	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (!priv) {
		mutex_unlock(&bcm6858_offload_lock);
		return;
	}

	spin_lock_bh(&priv->hw_lock);
	spin_lock(&priv->tx_lock);

	/* 1. Drain any remaining RED-dropped FPM tokens across all 32 slots */
	if (priv->fpm_tx_ready && priv->fpm) {
		for (s = 0; s < 32U; s++) {
			void __iomem *e = c1_mem + 0x0600U + (s << 3);
			u32 w0 = bcm6858_be32_read(e + 0x00U);

			if (w0 & BIT(31)) {
				u32 len = bcm6858_be32_read(e + 0x04U);

				writel_relaxed(0U, e + 0x00U);
				bcm6858_fpm_free_token(priv, w0 & 0x1ffffU,
						       len ? len : 64U);
			}
		}
	}

	/* 2. Free any stranded Host TX Q0..Q7 FPM/SBPM descriptors */
	for (q = 0; q < BCM6858_TX_C1_NUM_QUEUES; q++) {
		for (s = 0; s < 32U; s++) {
			void __iomem *sl = c1_mem + 0x0800U + (q << 9) + (s << 4);
			u32 w1 = bcm6858_be32_read(sl + 0x00U);

			if (w1 != 0U) {
				u32 w3 = bcm6858_be32_read(sl + 0x0cU);

				writel_relaxed(0U, sl + 0x00U);
				if (w3 & BIT(30)) {
					u16 bn0 = (u16)(w3 & BCM6858_SBPM_BN_MASK);

					if (bn0 < BCM6858_SBPM_MAX_BNS)
						bcm6858_sbpm_free(priv, bn0);
				} else if (priv->fpm_tx_ready && priv->fpm) {
					u32 len = w1 & 0x3fffU;

					bcm6858_fpm_free_token(priv, w3 & 0x1ffffU,
							       len ? len : 64U);
				}
			}
		}
	}

	/* 3. Free any stranded Core 0 -> Core 1 fastpath SBPM chains (DDR IPC + legacy SRAM) */
	if (priv->ipc_ddr_va) {
		dma_rmb();
		for (p = 0; p < BCM6858_MAX_PORTS; p++) {
			for (s = 0; s < 64U; s++) {
				u8 *sl = (u8 *)priv->ipc_ddr_va + 0x7000U +
					 (p << 10) + (s << 4);
				u32 w1 = get_unaligned_be32(sl + 0x0cU);

				if (w1 != 0U) {
					u32 w3 = get_unaligned_be32(sl + 0x04U);
					u16 bn0 = (u16)(w3 & BCM6858_SBPM_BN_MASK);

					memset(sl, 0, 16U);
					if ((w3 & BIT(30)) && bn0 < BCM6858_SBPM_MAX_BNS)
						bcm6858_sbpm_free(priv, bn0);
				}
			}
		}
		/* Also reclaim any stranded upstream WFO FPM PDs (Core 8/9 -> Core 1) */
		for (p = 0; p < 2U; p++) {
			u32 roff = p ? 0xb000U : 0xac00U;

			for (s = 0; s < 64U; s++) {
				u8 *sl = (u8 *)priv->ipc_ddr_va + roff + (s << 4);
				u32 w1 = get_unaligned_be32(sl + 0x0cU);

				if (w1 != 0U) {
					u32 w3 = get_unaligned_be32(sl + 0x04U);
					u32 len = w1 & 0x3fffU;

					memset(sl, 0, 16U);
					if (!(w3 & BIT(30)))
						bcm6858_fpm_free_token(priv,
								       w3 & 0x1ffffU,
								       len ? len : 64U);
				}
			}
		}
		dma_wmb();
	}
	for (p = 0; p < BCM6858_MAX_PORTS; p++) {
		for (s = 0; s < 64U; s++) {
			void __iomem *sl = c1_mem + 0x2000U + (p << 10) + (s << 4);
			u32 w1 = bcm6858_be32_read(sl + 0x0cU);

			if (w1 != 0U) {
				u32 w3 = bcm6858_be32_read(sl + 0x04U);
				u16 bn0 = (u16)(w3 & BCM6858_SBPM_BN_MASK);

				writel_relaxed(0U, sl + 0x00U);
				writel_relaxed(0U, sl + 0x04U);
				writel_relaxed(0U, sl + 0x0cU);
				if ((w3 & BIT(30)) && bn0 < BCM6858_SBPM_MAX_BNS)
					bcm6858_sbpm_free(priv, bn0);
			}
		}
	}

	/* 4. Wait briefly for <=6 in-flight BBH_TX frames, then free FP_C1_FREE_RING */
	udelay(100);
	for (p = 0; p < BCM6858_MAX_PORTS; p++) {
		u8 head = readb_relaxed(c1_mem + 0x0110U + p);
		u8 tail = readb_relaxed(c1_mem + 0x0118U + p);
		u32 n = 0;

		while (head != tail && n < BCM6858_BBH_FP_FREE_SLOTS) {
			u32 off = 0x0200U + (p << 5) + ((u32)(head & 7U) << 2);
			u32 entry = bcm6858_be32_read(c1_mem + off);
			u16 bn0 = (u16)(entry & BCM6858_SBPM_BN_MASK);

			if (bn0 < BCM6858_SBPM_MAX_BNS)
				bcm6858_sbpm_free(priv, bn0);
			head++;
			n++;
		}
		writeb_relaxed(head, c1_mem + 0x0110U + p);
	}

	if (priv->rnr_mem0) {
		for (i = 0; i < BCM6858_MAX_PORTS; i++)
			priv->tx_seq[i] = readb_relaxed(
				priv->rnr_mem0 + BCM6858_BBH_HOST_TX_CNT + i);
		if (priv->pon_configured) {
			for (i = 0; i < 48U; i += 4U)
				writel_relaxed(readl_relaxed(c1_mem + BCM6858_C1_WAN_FP_CNT + i),
					       priv->rnr_mem0 + BCM6858_BBH_WAN_FP_TX_CNT + i);
		}
	}

	spin_unlock(&priv->tx_lock);
	spin_unlock_bh(&priv->hw_lock);
	mutex_unlock(&bcm6858_offload_lock);
}

static int bcm6858_do_set_rx_dma_core(bool enable, void __iomem *c3_mem,
				      struct device *dma_dev, void *ddr_va,
				      dma_addr_t ddr_pa)
{
	struct bcm6858_xrdp_priv *priv;
	unsigned long flags;
	bool was_running;

	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (!priv) {
		mutex_unlock(&bcm6858_offload_lock);
		return -ENODEV;
	}
	if (enable) {
		if (!c3_mem || !ddr_va) {
			mutex_unlock(&bcm6858_offload_lock);
			return -EINVAL;
		}
		mutex_lock(&priv->state_lock);
		was_running = priv->rx_running;
		if (was_running) {
			spin_lock_irqsave(&priv->ier_lock, flags);
			priv->ier_mask &= ~BIT(0);
			writel_relaxed(priv->ier_mask,
				       bcm6858_ubus_slv(priv) + BCM6858_UBUS_SLV_IER);
			wmb();
			spin_unlock_irqrestore(&priv->ier_lock, flags);
			if (priv->rx_irq > 0)
				synchronize_irq(priv->rx_irq);
			if (priv->napi_dev)
				napi_disable(&priv->rx_napi);
		}

		spin_lock_bh(&priv->hw_lock);
		/* Flush Core 0 legacy RX ring BEFORE Core 3 owns global SBPM_NEXT */
		bcm6858_bbh_rx_flush_locked(priv);
		bcm6858_sbpm_free_wait(priv);
		priv->rx_c3_mem = c3_mem;
		priv->rx_c3_dma_dev = dma_dev;
		priv->rx_c3_ddr_va = ddr_va;
		priv->rx_c3_ddr_pa = ddr_pa;
		priv->rx_c3_cons = 0;
		if (priv->rnr_mem0)
			bcm6858_be32_write(0U, priv->rnr_mem0 + BCM6858_BBH_TAP_C3_TAIL);
		spin_lock_irqsave(&priv->ier_lock, flags);
		smp_wmb();
		WRITE_ONCE(priv->rx_c3_active, true);
		spin_unlock_irqrestore(&priv->ier_lock, flags);
		spin_unlock_bh(&priv->hw_lock);

		if (was_running && priv->napi_dev) {
			napi_enable(&priv->rx_napi);
			spin_lock_irqsave(&priv->ier_lock, flags);
			if (!READ_ONCE(priv->stopping) &&
			    READ_ONCE(priv->rx_running)) {
				if (READ_ONCE(priv->use_rx_irq)) {
					writel_relaxed(BIT(0),
						       bcm6858_ubus_slv(priv) + BCM6858_UBUS_SLV_ISR);
					wmb();
					priv->ier_mask |= BIT(0);
					writel_relaxed(priv->ier_mask,
						       bcm6858_ubus_slv(priv) + BCM6858_UBUS_SLV_IER);
					wmb();
					napi_schedule_irqoff(&priv->rx_napi);
				} else {
					hrtimer_start(&priv->rx_timer,
						      ns_to_ktime(BCM6858_POLL_FAST_NS),
						      HRTIMER_MODE_REL);
				}
			}
			spin_unlock_irqrestore(&priv->ier_lock, flags);
		}
		mutex_unlock(&priv->state_lock);
	} else {
		mutex_lock(&priv->state_lock);
		was_running = priv->rx_running;
		spin_lock_irqsave(&priv->ier_lock, flags);
		WRITE_ONCE(priv->rx_c3_active, false);
		if (was_running) {
			priv->ier_mask &= ~BIT(0);
			writel_relaxed(priv->ier_mask,
				       bcm6858_ubus_slv(priv) + BCM6858_UBUS_SLV_IER);
			wmb();
		}
		spin_unlock_irqrestore(&priv->ier_lock, flags);

		if (was_running && priv->rx_irq > 0)
			synchronize_irq(priv->rx_irq);
		if (was_running && priv->napi_dev)
			napi_disable(&priv->rx_napi);

		spin_lock_bh(&priv->hw_lock);
		priv->rx_c3_mem = NULL;
		priv->rx_c3_dma_dev = NULL;
		priv->rx_c3_ddr_va = NULL;
		priv->rx_c3_ddr_pa = 0;
		priv->rx_synced = false;
		spin_unlock_bh(&priv->hw_lock);

		if (was_running && priv->napi_dev) {
			napi_enable(&priv->rx_napi);
			spin_lock_irqsave(&priv->ier_lock, flags);
			if (!READ_ONCE(priv->stopping) &&
			    READ_ONCE(priv->rx_running)) {
				if (READ_ONCE(priv->use_rx_irq)) {
					writel_relaxed(BIT(0),
						       bcm6858_ubus_slv(priv) + BCM6858_UBUS_SLV_ISR);
					wmb();
					priv->ier_mask |= BIT(0);
					writel_relaxed(priv->ier_mask,
						       bcm6858_ubus_slv(priv) + BCM6858_UBUS_SLV_IER);
					wmb();
					napi_schedule_irqoff(&priv->rx_napi);
				} else {
					hrtimer_start(&priv->rx_timer,
						      ns_to_ktime(BCM6858_POLL_FAST_NS),
						      HRTIMER_MODE_REL);
				}
			}
			spin_unlock_irqrestore(&priv->ier_lock, flags);
		}
		mutex_unlock(&priv->state_lock);
	}
	mutex_unlock(&bcm6858_offload_lock);
	return 0;
}

static int bcm6858_do_set_rx_rss_quad(u8 q_idx, bool enable,
				      void __iomem *core_mem,
				      struct device *dma_dev, void *ddr_va,
				      dma_addr_t ddr_pa)
{
	static const u32 tail_offs[BCM6858_RX_RSS_QUADS] = {
		BCM6858_BBH_TAP_C7_TAIL,
		BCM6858_BBH_TAP_C11_TAIL,
		BCM6858_BBH_TAP_C15_TAIL,
	};
	static const u32 itr_offs[BCM6858_RX_RSS_QUADS] = {
		BCM6858_BBH_RX_IRQ1_ITR_VAL,
		BCM6858_BBH_RX_IRQ2_ITR_VAL,
		BCM6858_BBH_RX_IRQ3_ITR_VAL,
	};
	struct bcm6858_xrdp_priv *priv;
	struct bcm6858_rx_rss_quad *rq;
	unsigned long flags;
	bool was_running;
	u32 irq_bit;
	u8 slot;

	if (q_idx < 1U || q_idx > BCM6858_RX_RSS_QUADS)
		return -EINVAL;
	slot = q_idx - 1U;
	irq_bit = BIT(q_idx);

	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (!priv) {
		mutex_unlock(&bcm6858_offload_lock);
		return -ENODEV;
	}
	rq = &priv->rx_rss[slot];

	if (enable) {
		if (!core_mem || !ddr_va) {
			mutex_unlock(&bcm6858_offload_lock);
			return -EINVAL;
		}
		if (rq->irq <= 0 || !rq->napi_dev) {
			dev_warn(priv->dev,
				 "Core %u RX RSS (Q%u) requires GIC_SPI %u in DT\n",
				 rq->core_id, q_idx, 128U + q_idx);
			mutex_unlock(&bcm6858_offload_lock);
			return -EOPNOTSUPP;
		}

		mutex_lock(&priv->state_lock);
		was_running = priv->rx_running;
		spin_lock_irqsave(&priv->ier_lock, flags);
		WRITE_ONCE(rq->active, false);
		priv->ier_mask &= ~irq_bit;
		writel_relaxed(priv->ier_mask,
			       bcm6858_ubus_slv(priv) + BCM6858_UBUS_SLV_IER);
		wmb();
		spin_unlock_irqrestore(&priv->ier_lock, flags);

		synchronize_irq(rq->irq);
		if (was_running)
			napi_disable(&rq->napi);

		rq->core_mem = core_mem;
		rq->dma_dev = dma_dev;
		rq->ddr_va = ddr_va;
		rq->ddr_pa = ddr_pa;
		rq->cons_idx = 0U;
		if (priv->rnr_mem0) {
			bcm6858_be32_write(0U, priv->rnr_mem0 + tail_offs[slot]);
			bcm6858_be32_write(irq_bit, priv->rnr_mem0 + itr_offs[slot]);
		}
		smp_wmb();

		if (was_running)
			napi_enable(&rq->napi);
		spin_lock_irqsave(&priv->ier_lock, flags);
		WRITE_ONCE(rq->active, true);
		if (was_running && !READ_ONCE(priv->stopping) &&
		    READ_ONCE(priv->use_rx_irq)) {
			writel_relaxed(irq_bit,
				       bcm6858_ubus_slv(priv) + BCM6858_UBUS_SLV_ISR);
			wmb();
			priv->ier_mask |= irq_bit;
			writel_relaxed(priv->ier_mask,
				       bcm6858_ubus_slv(priv) + BCM6858_UBUS_SLV_IER);
			wmb();
			napi_schedule_irqoff(&rq->napi);
		}
		spin_unlock_irqrestore(&priv->ier_lock, flags);
		mutex_unlock(&priv->state_lock);
	} else {
		mutex_lock(&priv->state_lock);
		was_running = priv->rx_running;
		spin_lock_irqsave(&priv->ier_lock, flags);
		WRITE_ONCE(rq->active, false);
		priv->ier_mask &= ~irq_bit;
		writel_relaxed(priv->ier_mask,
			       bcm6858_ubus_slv(priv) + BCM6858_UBUS_SLV_IER);
		wmb();
		spin_unlock_irqrestore(&priv->ier_lock, flags);

		if (rq->irq > 0)
			synchronize_irq(rq->irq);
		if (was_running && rq->napi_dev)
			napi_disable(&rq->napi);

		rq->core_mem = NULL;
		rq->dma_dev = NULL;
		rq->ddr_va = NULL;
		rq->ddr_pa = 0;

		if (was_running && rq->napi_dev)
			napi_enable(&rq->napi);
		mutex_unlock(&priv->state_lock);
	}
	mutex_unlock(&bcm6858_offload_lock);
	return 0;
}

static int bcm6858_do_set_rx_rss_core(bool enable, void __iomem *c7_mem,
				      struct device *dma_dev, void *ddr_va,
				      dma_addr_t ddr_pa)
{
	return bcm6858_do_set_rx_rss_quad(1U, enable, c7_mem, dma_dev,
					  ddr_va, ddr_pa);
}

static int bcm6858_do_set_fp10g_core(bool enable, void __iomem *c10_mem,
				     void __iomem *c10_wakeup)
{
	struct bcm6858_xrdp_priv *priv;
	unsigned long flags;

	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (!priv) {
		mutex_unlock(&bcm6858_offload_lock);
		return -ENODEV;
	}
	if (enable && (!c10_mem || !c10_wakeup)) {
		mutex_unlock(&bcm6858_offload_lock);
		return -EINVAL;
	}

	spin_lock_irqsave(&priv->fp10g_lock, flags);
	if (enable) {
		priv->c10_mem = c10_mem;
		priv->c10_wakeup = c10_wakeup;
		if (priv->rnr_mem0)
			bcm6858_be32_write(0U, priv->rnr_mem0 +
					   BCM6858_BBH_TAP_C10_TAIL);
		smp_wmb();
		WRITE_ONCE(priv->fp10g_en, true);
	} else {
		WRITE_ONCE(priv->fp10g_en, false);
		priv->c10_mem = NULL;
		priv->c10_wakeup = NULL;
	}
	spin_unlock_irqrestore(&priv->fp10g_lock, flags);
	mutex_unlock(&bcm6858_offload_lock);
	return 0;
}

static void bcm6858_fdb_tap_rx(struct bcm6858_xrdp_priv *priv,
			       struct bcm6858_port *port, u8 q_idx,
			       const u8 *data, u32 len)
{
	struct bcm6858_fdb_cache *fc;
	u32 vid = 1U, w0, w1, w2, w3;
	unsigned long flags, now;

	if (likely(!READ_ONCE(priv->fdb_c4_active)))
		return;
	if (!port || !data || len < ETH_HLEN || q_idx >= BCM6858_RX_NUM_QUADS)
		return;

	if (get_unaligned_be16(data + 12) == ETH_P_8021Q && len >= ETH_HLEN + 4U)
		vid = get_unaligned_be16(data + 14) & 0x0fffU;

	/*
	 * Fast per-port per-RX-queue dedup: immediately tap every new SMAC / VLAN /
	 * port-move with ZERO cross-CPU cacheline sharing, and refresh steady-state
	 * learned MACs once per second instead of issuing 5 uncached UBUS4 MMIO
	 * writes + 2 barriers on every data packet.
	 */
	fc = &port->fdb_cache[q_idx];
	now = jiffies;
	if (likely(fc->valid &&
		   fc->vid == (u16)vid &&
		   ether_addr_equal_unaligned(fc->smac, data + 6) &&
		   time_before(now, fc->jiffies + HZ)))
		return;

	memcpy(fc->smac, data + 6, ETH_ALEN);
	fc->vid = (u16)vid;
	fc->jiffies = now;
	fc->valid = true;

	w0 = BIT(31) | ((u32)(port->lport_id & 0x1fU) << 24) |
	     ((vid & 0x0fffU) << 12) | (len & 0x0fffU);
	w1 = get_unaligned_be32(data + 0);
	w2 = ((u32)get_unaligned_be16(data + 4) << 16) |
	     get_unaligned_be16(data + 6);
	w3 = get_unaligned_be32(data + 8);

	spin_lock_irqsave(&priv->fdb_lock, flags);
	if (priv->fdb_c4_active && priv->fdb_c4_mem && priv->fdb_c4_wakeup) {
		u32 tail = priv->fdb_c4_tail & 63U;
		void __iomem *slot = priv->fdb_c4_mem + 0x0800U + (tail << 4);

		priv->fdb_c4_tail = (tail + 1U) & 63U;
		bcm6858_be32_write(w1, slot + 0x04U);
		bcm6858_be32_write(w2, slot + 0x08U);
		bcm6858_be32_write(w3, slot + 0x0cU);
		wmb();
		bcm6858_be32_write(w0, slot + 0x00U);
		wmb();
		writel_relaxed(0U, priv->fdb_c4_wakeup);
	}
	spin_unlock_irqrestore(&priv->fdb_lock, flags);
}

static int bcm6858_do_set_fdb_core(bool enable, void __iomem *c4_mem,
				   void __iomem *c4_wakeup)
{
	struct bcm6858_xrdp_priv *priv;
	unsigned long flags;

	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (!priv) {
		mutex_unlock(&bcm6858_offload_lock);
		return -ENODEV;
	}
	spin_lock_irqsave(&priv->fdb_lock, flags);
	if (enable && c4_mem && c4_wakeup) {
		priv->fdb_c4_mem = c4_mem;
		priv->fdb_c4_wakeup = c4_wakeup;
		priv->fdb_c4_tail = 0U;
		WRITE_ONCE(priv->fdb_c4_active, true);
	} else {
		WRITE_ONCE(priv->fdb_c4_active, false);
		priv->fdb_c4_mem = NULL;
		priv->fdb_c4_wakeup = NULL;
		priv->fdb_c4_tail = 0U;
	}
	spin_unlock_irqrestore(&priv->fdb_lock, flags);
	mutex_unlock(&bcm6858_offload_lock);
	return 0;
}

static void bcm6858_do_set_ipc_ddr_pa(dma_addr_t pa, void *va)
{
	struct bcm6858_xrdp_priv *priv;

	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (priv) {
		spin_lock_bh(&priv->hw_lock);
		spin_lock(&priv->tx_lock);
		priv->ipc_ddr_pa = pa;
		priv->ipc_ddr_va = va;
		if (va) {
			u32 s;

			put_unaligned_be32(((u32)priv->pon_def_flow << 8) |
					   priv->pon_def_tcont,
					   (u8 *)va + 0xb410U);
			for (s = 0; s < 8U && s < BCM6858_BBH_SMAC_SLOTS; s++) {
				if (priv->smac_valid_mask & BIT(s)) {
					u8 *mdst = (u8 *)va + 0xb440U + s * 8U;

					memcpy(mdst, priv->smac_tbl[s], ETH_ALEN);
					mdst[6] = 0;
					mdst[7] = 0;
				}
			}
			dma_wmb();
		}
		if (priv->rnr_mem0) {
			bcm6858_be32_write((u32)pa,
					   priv->rnr_mem0 + BCM6858_BBH_FP_IPC_DDR_PA);
			wmb();
		}
		spin_unlock(&priv->tx_lock);
		spin_unlock_bh(&priv->hw_lock);
	}
	mutex_unlock(&bcm6858_offload_lock);
}

/*
 * Core 13 (hw_netflow_filter): Zero-alloc IPv4 5-tuple + DNS QNAME + TLS SNI
 * extractor with live action=drop enforcement and non-blocking push into Core 13
 * Q13_IN_RING (0x0800, 32 x 64B slots).
 */
static u32 bcm6858_nf_extract_dns_qname(const u8 *pay, u32 pay_len,
					char *out, u32 out_max)
{
	u32 pos = 12U, len = 0U;
	u16 qdcount;

	if (pay_len < 14U)
		return 0U;
	qdcount = get_unaligned_be16(pay + 4U);
	if (qdcount == 0U || qdcount > 16U)
		return 0U;

	while (pos < pay_len) {
		u8 llen = pay[pos++];
		u32 i;

		if (llen == 0U)
			break;
		if ((llen & 0xc0U) != 0U || pos + llen > pay_len)
			return 0U;
		if (len > 0U && len < out_max)
			out[len++] = '.';
		for (i = 0; i < llen; i++) {
			unsigned char ch = pay[pos + i];

			if (ch >= 'A' && ch <= 'Z')
				ch = (unsigned char)(ch + ('a' - 'A'));
			if (ch <= 0x20U || ch >= 0x7fU)
				return 0U;
			if (len < out_max)
				out[len++] = (char)ch;
		}
		pos += llen;
		if (len >= out_max)
			break;
	}
	return len;
}

static u32 bcm6858_nf_extract_tls_sni(const u8 *pay, u32 pay_len,
				      char *out, u32 out_max)
{
	u32 pos, ext_len, ext_end;

	/* TLS Record (0x16 0x03 0x00..0x04) + Handshake ClientHello (0x01) */
	if (pay_len < 48U || pay[0] != 0x16U || pay[1] != 0x03U || pay[5] != 0x01U)
		return 0U;
	pos = 43U;
	/* Session ID */
	if (pos + 1U > pay_len)
		return 0U;
	pos += 1U + pay[pos];
	/* Cipher Suites */
	if (pos + 2U > pay_len)
		return 0U;
	pos += 2U + get_unaligned_be16(pay + pos);
	/* Compression Methods */
	if (pos + 1U > pay_len)
		return 0U;
	pos += 1U + pay[pos];
	/* Extensions */
	if (pos + 2U > pay_len)
		return 0U;
	ext_len = get_unaligned_be16(pay + pos);
	pos += 2U;
	ext_end = min_t(u32, pay_len, pos + ext_len);

	while (pos + 4U <= ext_end) {
		u16 etype = get_unaligned_be16(pay + pos);
		u16 elen = get_unaligned_be16(pay + pos + 2U);

		pos += 4U;
		if (pos + elen > ext_end)
			break;
		if (etype == 0x0000U && elen >= 5U) {
			u8 ntype = pay[pos + 2U];
			u16 nlen = get_unaligned_be16(pay + pos + 3U);

			if (ntype == 0x00U && nlen > 0U && 5U + nlen <= elen) {
				u32 start = (nlen > out_max) ? (nlen - out_max) : 0U;
				u32 cpy = min_t(u32, nlen, out_max);
				u32 i;

				for (i = 0; i < cpy; i++) {
					unsigned char ch = pay[pos + 5U + start + i];

					if (ch >= 'A' && ch <= 'Z')
						ch = (unsigned char)(ch + ('a' - 'A'));
					if (ch <= 0x20U || ch >= 0x7fU)
						return 0U;
					out[i] = (char)ch;
				}
				return cpy;
			}
			return 0U;
		}
		pos += elen;
	}
	return 0U;
}

static bool bcm6858_netflow_tap_pkt(struct bcm6858_xrdp_priv *priv, u8 port_id,
				    const u8 *data, u32 len, bool is_rx)
{
	u16 et;
	u32 off = ETH_HLEN, ihl, l4_hdr = 0, sip, dip;
	u16 sp = 0, dp = 0;
	u8 proto, htype = 0;
	char full_host[64];
	u32 full_hlen = 0;
	u8 host44[44];
	u32 hlen44 = 0, tcam_meta = 0;
	unsigned long flags;
	bool drop = false;
	int vlan_depth;

	(void)port_id;
	(void)is_rx;
	if (likely(!READ_ONCE(priv->nf_c13_active)))
		return false;
	if (!data || len < ETH_HLEN + 20U)
		return false;

	et = get_unaligned_be16(data + 12U);
	for (vlan_depth = 0;
	     vlan_depth < 2 &&
	     (et == ETH_P_8021Q || et == ETH_P_8021AD) &&
	     len >= off + 4U;
	     vlan_depth++) {
		et = get_unaligned_be16(data + off + 2U);
		off += 4U;
	}
	if (et == ETH_P_PPP_SES && len >= off + 8U) {
		if (get_unaligned_be16(data + off + 6U) != 0x0021U)
			return false;
		et = ETH_P_IP;
		off += 8U;
	}
	if (et != ETH_P_IP || len < off + 20U)
		return false;
	if ((data[off] >> 4) != 4U)
		return false;
	ihl = (u32)(data[off] & 0x0fU) * 4U;
	if (ihl < 20U || len < off + ihl)
		return false;

	proto = data[off + 9U];
	sip = get_unaligned_be32(data + off + 12U);
	dip = get_unaligned_be32(data + off + 16U);

	if (proto == IPPROTO_UDP && len >= off + ihl + 8U) {
		sp = get_unaligned_be16(data + off + ihl);
		dp = get_unaligned_be16(data + off + ihl + 2U);
		l4_hdr = 8U;
		if (sp == 53U || dp == 53U) {
			u32 pay_off = off + ihl + l4_hdr;

			full_hlen = bcm6858_nf_extract_dns_qname(
				data + pay_off, len - pay_off,
				full_host, sizeof(full_host) - 1U);
			if (full_hlen > 0U)
				htype = 1U;
		}
	} else if (proto == IPPROTO_TCP && len >= off + ihl + 20U) {
		sp = get_unaligned_be16(data + off + ihl);
		dp = get_unaligned_be16(data + off + ihl + 2U);
		l4_hdr = (u32)((data[off + ihl + 12U] >> 4) & 0x0fU) * 4U;
		if (l4_hdr >= 20U && len > off + ihl + l4_hdr + 47U) {
			u32 pay_off = off + ihl + l4_hdr;

			if (data[pay_off] == 0x16U && data[pay_off + 1U] == 0x03U) {
				full_hlen = bcm6858_nf_extract_tls_sni(
					data + pay_off, len - pay_off,
					full_host, sizeof(full_host) - 1U);
				if (full_hlen > 0U)
					htype = 2U;
			}
		}
	}

	if (full_hlen > 0U) {
		u32 start = (full_hlen > 44U) ? (full_hlen - 44U) : 0U;

		hlen44 = min_t(u32, full_hlen, 44U);
		memset(host44, 0, sizeof(host44));
		memcpy(host44, full_host + start, hlen44);
	}
	if (READ_ONCE(priv->fp_policy_flags) & BCM6858_FP_POLICY_TCAM_EN)
		tcam_meta = BIT(31);

	spin_lock_irqsave(&priv->nf_lock, flags);
	if (full_hlen > 0U && priv->nf_drop_cnt > 0U) {
		u32 i;

		for (i = 0; i < priv->nf_drop_cnt; i++) {
			u32 plen = priv->nf_drop_lens[i];

			if (plen > 0U && full_hlen >= plen &&
			    (full_hlen == plen ||
			     full_host[full_hlen - plen - 1U] == '.') &&
			    memcmp(full_host + (full_hlen - plen),
				   priv->nf_drop_pats[i], plen) == 0) {
				drop = true;
				break;
			}
		}
	}

	if (priv->nf_c13_active && priv->nf_c13_mem && priv->nf_c13_wakeup) {
		u32 prod = priv->nf_c13_prod & 31U;
		void __iomem *slot = priv->nf_c13_mem + 0x0800U + (prod << 6);

		if (likely(!(bcm6858_be32_read(slot + 0x00U) & BIT(31)))) {
			u32 hdr = BIT(31) | ((u32)(htype & 7U) << 28) |
				  ((hlen44 & 0x3fU) << 22) |
				  ((u32)proto << 14) |
				  min_t(u32, len, 0x3fffU);
			u32 i;

			bcm6858_be32_write(sip, slot + 0x04U);
			bcm6858_be32_write(dip, slot + 0x08U);
			bcm6858_be32_write(((u32)sp << 16) | dp, slot + 0x0cU);
			if (hlen44 > 0U) {
				u32 nbytes = ALIGN(hlen44, 4U);

				for (i = 0; i < nbytes; i += 4U)
					bcm6858_be32_write(
						get_unaligned_be32(host44 + i),
						slot + 0x10U + i);
			}
			bcm6858_be32_write(tcam_meta, slot + 0x3cU);
			wmb();
			bcm6858_be32_write(hdr, slot + 0x00U);
			priv->nf_c13_prod = (prod + 1U) & 31U;
			wmb();
			writel_relaxed(0U, priv->nf_c13_wakeup);
		} else {
			writel_relaxed(0U, priv->nf_c13_wakeup);
		}
	}
	spin_unlock_irqrestore(&priv->nf_lock, flags);
	return drop;
}

static int bcm6858_do_set_netflow_core(bool enable, void __iomem *c13_mem,
				       void __iomem *c13_wakeup)
{
	struct bcm6858_xrdp_priv *priv;
	unsigned long flags;

	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (!priv) {
		mutex_unlock(&bcm6858_offload_lock);
		return -ENODEV;
	}
	spin_lock_irqsave(&priv->nf_lock, flags);
	if (enable && c13_mem && c13_wakeup) {
		priv->nf_c13_mem = c13_mem;
		priv->nf_c13_wakeup = c13_wakeup;
		priv->nf_c13_prod = 0U;
		WRITE_ONCE(priv->nf_c13_active, true);
	} else {
		WRITE_ONCE(priv->nf_c13_active, false);
		priv->nf_c13_mem = NULL;
		priv->nf_c13_wakeup = NULL;
		priv->nf_c13_prod = 0U;
		priv->nf_drop_cnt = 0U;
	}
	spin_unlock_irqrestore(&priv->nf_lock, flags);
	mutex_unlock(&bcm6858_offload_lock);
	return 0;
}

static void bcm6858_do_sync_netflow_drops(const char (*pats)[56],
					  const u8 *lens, u32 cnt)
{
	struct bcm6858_xrdp_priv *priv;
	unsigned long flags;
	u32 i, n = min_t(u32, cnt, 16U);

	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (!priv) {
		mutex_unlock(&bcm6858_offload_lock);
		return;
	}
	spin_lock_irqsave(&priv->nf_lock, flags);
	priv->nf_drop_cnt = n;
	for (i = 0; i < n; i++) {
		u8 plen = min_t(u8, lens[i], 54U);

		priv->nf_drop_lens[i] = plen;
		memcpy(priv->nf_drop_pats[i], pats[i], plen);
		priv->nf_drop_pats[i][plen] = '\0';
	}
	spin_unlock_irqrestore(&priv->nf_lock, flags);
	mutex_unlock(&bcm6858_offload_lock);
}

static void bcm6858_do_push_netflow_flow(u8 proto, __be32 saddr, __be32 daddr,
					 __be16 sport, __be16 dport, u16 pkt_len,
					 u32 tcam_meta)
{
	struct bcm6858_xrdp_priv *priv;
	unsigned long flags;

	priv = g_bcm6858_priv;
	if (!priv || !READ_ONCE(priv->nf_c13_active))
		return;

	spin_lock_irqsave(&priv->nf_lock, flags);
	if (priv->nf_c13_active && priv->nf_c13_mem && priv->nf_c13_wakeup) {
		u32 prod = priv->nf_c13_prod & 31U;
		void __iomem *slot = priv->nf_c13_mem + 0x0800U + (prod << 6);

		if (likely(!(bcm6858_be32_read(slot + 0x00U) & BIT(31)))) {
			u32 hdr = BIT(31) | ((u32)proto << 14) |
				  min_t(u32, pkt_len ? pkt_len : 64U, 0x3fffU);

			bcm6858_be32_write(ntohl(saddr), slot + 0x04U);
			bcm6858_be32_write(ntohl(daddr), slot + 0x08U);
			bcm6858_be32_write(((u32)ntohs(sport) << 16) |
					   ntohs(dport), slot + 0x0cU);
			bcm6858_be32_write(tcam_meta, slot + 0x3cU);
			wmb();
			bcm6858_be32_write(hdr, slot + 0x00U);
			priv->nf_c13_prod = (prod + 1U) & 31U;
			wmb();
			writel_relaxed(0U, priv->nf_c13_wakeup);
		}
	}
	spin_unlock_irqrestore(&priv->nf_lock, flags);
}

/*
 * Core 14 (hw_tap_burst): Non-blocking packet feed into Q14_IN_RING (0x0800,
 * 16 x 256B). When tap_en=0, writes only 8B metadata (caplen=0) for zero-copy
 * 1ms microburst telemetry; when tap_en=1, copies up to 240B Ethernet prefix
 * for hardware DDR .pcap capture.
 */
static void bcm6858_hw_tap_pkt(struct bcm6858_xrdp_priv *priv, u8 port_id,
			       const u8 *data, u32 len)
{
	u32 cfg1, ts_ms;
	unsigned long flags;

	if (likely(!READ_ONCE(priv->tap_c14_active)))
		return;
	if (!data || len == 0U || port_id >= 16U)
		return;

	cfg1 = READ_ONCE(priv->tap_c14_cfg1);
	if (!((cfg1 >> 8) & BIT(port_id)))
		return;

	ts_ms = (u32)ktime_to_ms(ktime_get_boottime());
	if (!ts_ms)
		ts_ms = 1U;

	spin_lock_irqsave(&priv->tap_lock, flags);
	if (priv->tap_c14_active && priv->tap_c14_mem && priv->tap_c14_wakeup) {
		u32 cur_cfg1 = priv->tap_c14_cfg1;
		bool tap_en = (cur_cfg1 & 1U) != 0U;
		u32 prod = priv->tap_c14_prod & 15U;
		void __iomem *slot = priv->tap_c14_mem + 0x0800U + (prod << 8);

		if (likely(!(bcm6858_be32_read(slot + 0x00U) & BIT(31)))) {
			u32 caplen = 0U;
			u32 origlen = min_t(u32, len, 0xffffU);

			if (tap_en) {
				u8 tmp[240];
				u32 i, nbytes;

				caplen = min_t(u32, len, 240U);
				nbytes = ALIGN(caplen, 4U);
				memcpy(tmp, data, caplen);
				if (nbytes > caplen)
					memset(tmp + caplen, 0, nbytes - caplen);
				for (i = 0; i < nbytes; i += 4U)
					bcm6858_be32_write(
						get_unaligned_be32(tmp + i),
						slot + 0x10U + i);
			}
			bcm6858_be32_write(ts_ms, slot + 0x04U);
			wmb();
			bcm6858_be32_write(BIT(31) |
					   ((u32)(port_id & 0x7fU) << 24) |
					   ((caplen & 0xffU) << 16) |
					   origlen,
					   slot + 0x00U);
			priv->tap_c14_prod = (prod + 1U) & 15U;
			priv->tap_c14_pending++;
			if (tap_en || priv->tap_c14_pending >= 4U ||
			    ts_ms != priv->tap_c14_last_ms) {
				priv->tap_c14_pending = 0U;
				priv->tap_c14_last_ms = ts_ms;
				wmb();
				writel_relaxed(0U, priv->tap_c14_wakeup);
			}
		} else {
			priv->tap_c14_pending = 0U;
			priv->tap_c14_last_ms = ts_ms;
			writel_relaxed(0U, priv->tap_c14_wakeup);
		}
	}
	spin_unlock_irqrestore(&priv->tap_lock, flags);
}

static int bcm6858_do_set_hw_tap_core(bool enable, void __iomem *c14_mem,
				      void __iomem *c14_wakeup, u32 cfg1)
{
	struct bcm6858_xrdp_priv *priv;
	unsigned long flags;

	mutex_lock(&bcm6858_offload_lock);
	priv = g_bcm6858_priv;
	if (!priv) {
		mutex_unlock(&bcm6858_offload_lock);
		return -ENODEV;
	}
	spin_lock_irqsave(&priv->tap_lock, flags);
	if (enable && c14_mem && c14_wakeup) {
		bool newly_enabled = !priv->tap_c14_active ||
				     priv->tap_c14_mem != c14_mem;

		priv->tap_c14_mem = c14_mem;
		priv->tap_c14_wakeup = c14_wakeup;
		priv->tap_c14_cfg1 = cfg1;
		if (newly_enabled) {
			priv->tap_c14_prod = 0U;
			priv->tap_c14_pending = 0U;
			priv->tap_c14_last_ms = 0U;
		}
		WRITE_ONCE(priv->tap_c14_active, true);
	} else {
		WRITE_ONCE(priv->tap_c14_active, false);
		priv->tap_c14_mem = NULL;
		priv->tap_c14_wakeup = NULL;
		priv->tap_c14_cfg1 = 0U;
		priv->tap_c14_prod = 0U;
		priv->tap_c14_pending = 0U;
	}
	spin_unlock_irqrestore(&priv->tap_lock, flags);
	mutex_unlock(&bcm6858_offload_lock);
	return 0;
}

static void bcm6858_do_push_hw_tap_burst(u8 port_id, u32 bytes)
{
	struct bcm6858_xrdp_priv *priv;
	u32 ts_ms;
	unsigned long flags;

	priv = g_bcm6858_priv;
	if (!priv || !READ_ONCE(priv->tap_c14_active) ||
	    !bytes || port_id >= 16U)
		return;

	ts_ms = (u32)ktime_to_ms(ktime_get_boottime());
	if (!ts_ms)
		ts_ms = 1U;

	spin_lock_irqsave(&priv->tap_lock, flags);
	if (priv->tap_c14_active && priv->tap_c14_mem && priv->tap_c14_wakeup &&
	    ((priv->tap_c14_cfg1 >> 8) & BIT(port_id))) {
		u32 prod = priv->tap_c14_prod & 15U;
		void __iomem *slot = priv->tap_c14_mem + 0x0800U + (prod << 8);

		if (likely(!(bcm6858_be32_read(slot + 0x00U) & BIT(31)))) {
			u32 origlen = min_t(u32, bytes, 0xffffU);

			bcm6858_be32_write(ts_ms, slot + 0x04U);
			wmb();
			bcm6858_be32_write(BIT(31) |
					   ((u32)(port_id & 0x7fU) << 24) |
					   origlen,
					   slot + 0x00U);
			priv->tap_c14_prod = (prod + 1U) & 15U;
			priv->tap_c14_pending = 0U;
			priv->tap_c14_last_ms = ts_ms;
			wmb();
			writel_relaxed(0U, priv->tap_c14_wakeup);
		}
	}
	spin_unlock_irqrestore(&priv->tap_lock, flags);
}

static const struct bcm685xx_xrdp_backend_ops bcm6858_backend_ops = {
	.owner			= THIS_MODULE,
	.name			= "bcm6858_xrdp",
	.register_offload	= bcm6858_do_register_offload,
	.unregister_offload	= bcm6858_do_unregister_offload,
	.set_policer_mask	= bcm6858_do_set_policer_mask,
	.netdev_port_id		= bcm6858_do_netdev_port_id,
	.alloc_smac_idx		= bcm6858_do_alloc_smac_idx,
	.free_smac_idx		= bcm6858_do_free_smac_idx,
	.alloc_encap_idx	= bcm6858_do_alloc_encap_idx,
	.free_encap_idx		= bcm6858_do_free_encap_idx,
	.set_fastpath		= bcm6858_do_set_fastpath,
	.get_fpm_phys		= bcm6858_do_get_fpm_phys,
	.bpcm_read		= bcm6858_pmc_bpcm_read,
	.bpcm_write		= bcm6858_pmc_bpcm_write,
	.rnr_is_powered		= bcm6858_do_rnr_is_powered,
	.set_pinmux		= bcm6858_gpio_set_pinmux,
	.set_dispatch_mask	= bcm6858_do_set_dispatch_mask,
	.set_tx_core		= bcm6858_do_set_tx_core,
	.reclaim_tx_core	= bcm6858_do_reclaim_tx_core,
	.set_rx_dma_core	= bcm6858_do_set_rx_dma_core,
	.set_rx_rss_core	= bcm6858_do_set_rx_rss_core,
	.set_rx_rss_quad	= bcm6858_do_set_rx_rss_quad,
	.set_fp10g_core		= bcm6858_do_set_fp10g_core,
	.set_ipc_ddr_pa		= bcm6858_do_set_ipc_ddr_pa,
	.set_netflow_core	= bcm6858_do_set_netflow_core,
	.sync_netflow_drops	= bcm6858_do_sync_netflow_drops,
	.push_netflow_flow	= bcm6858_do_push_netflow_flow,
	.set_hw_tap_core	= bcm6858_do_set_hw_tap_core,
	.push_hw_tap_burst	= bcm6858_do_push_hw_tap_burst,
	.set_dpi_core		= bcm6858_do_set_dpi_core,
	.set_fdb_core		= bcm6858_do_set_fdb_core,
	.alloc_pktgen_buf	= bcm6858_do_alloc_pktgen_buf,
	.free_pktgen_buf	= bcm6858_do_free_pktgen_buf,
	.read_umac_tx_pkts	= bcm6858_do_read_umac_tx_pkts,
	.sync_host_tx_cnt	= bcm6858_do_sync_host_tx_cnt,
	.pktgen_tx_quiesce	= bcm6858_do_pktgen_tx_quiesce,
	.resync_host_tx_cnt	= bcm6858_do_resync_host_tx_cnt,
	.set_tcam_enabled	= bcm6858_do_set_tcam_enabled,
	.get_tcam_stats		= bcm6858_do_get_tcam_stats,
	.get_tcam_rule_hits	= bcm6858_do_get_tcam_rule_hits,
	.clear_tcam_rule_hits	= bcm6858_do_clear_tcam_rule_hits,
	.register_pon_ops	= bcm6858_do_register_pon_ops,
	.unregister_pon_ops	= bcm6858_do_unregister_pon_ops,
	.pon_configure		= bcm6858_do_pon_configure,
	.pon_set_link		= bcm6858_do_pon_set_link,
	.pon_cfg_flow		= bcm6858_do_pon_cfg_flow,
	.pon_set_default_tx	= bcm6858_do_pon_set_default_tx,
	.pon_flush_tcont	= bcm6858_do_pon_flush_tcont,
	.pon_xmit_raw		= bcm6858_do_pon_xmit_raw,
	.pon_get_stats		= bcm6858_do_pon_get_stats,
	.pon_get_bbh_diag	= bcm6858_do_pon_get_bbh_diag,
	.pon_add_offload_rx	= bcm6858_do_pon_add_offload_rx,
};

/* ------------------------------------------------------------------
 * Port Registration (eth0..eth3 + pon0) & Platform Probe / Remove
 * ------------------------------------------------------------------ */

static void bcm6858_assign_mac(struct bcm6858_xrdp_priv *priv,
			       struct net_device *ndev,
			       struct device_node *np, u32 inc)
{
	u8 mac[ETH_ALEN];

	if (np && !of_get_mac_address(np, mac) && is_valid_ether_addr(mac)) {
		eth_hw_addr_set(ndev, mac);
		return;
	}
	if (priv->has_base_mac) {
		memcpy(mac, priv->base_mac, ETH_ALEN);
		eth_addr_inc(mac);
		while (inc--)
			eth_addr_inc(mac);
		eth_hw_addr_set(ndev, mac);
		return;
	}
	eth_hw_addr_random(ndev);
}

static int bcm6858_register_lan_port(struct bcm6858_xrdp_priv *priv,
				     const char *label, u32 lport_id,
				     u32 phy_addr, phy_interface_t mode,
				     bool is_10g, bool mdi_pair_swap,
				     struct device_node *np,
				     struct device_node *phy_np, u32 mac_inc)
{
	struct net_device *ndev;
	struct bcm6858_port *port;
	int ret;

	if (lport_id >= BCM6858_MAX_PORTS || lport_id == BCM6858_PORT_PON)
		return -EINVAL;

	ndev = alloc_etherdev(sizeof(*port));
	if (!ndev)
		return -ENOMEM;

	SET_NETDEV_DEV(ndev, priv->dev);
	strscpy(ndev->name, label, IFNAMSIZ);
	ndev->netdev_ops = &bcm6858_netdev_ops;
	ndev->ethtool_ops = &bcm6858_ethtool_ops;
	ndev->min_mtu = ETH_ZLEN;
	ndev->max_mtu = 1982;
	/*
	 * Do NOT advertise NETIF_F_HW_CSUM or NETIF_F_SG: XRDP has no hardware
	 * TX checksum engine, and software skb_copy_and_csum_bits() directly
	 * into MEMREMAP_WC FPM DDR causes a 5.2x Cortex-A53 store-buffer stall
	 * (611 Mbps vs 3.17 Gbps on 10G eth3). Letting Linux compute L4 csum
	 * in L1 cache during copy_from_iter keeps GSO enabled and feeds linear
	 * skbs into SIMD memcpy -> WC FPM DDR at multi-Gbps with ~0 Retr!
	 */
	ndev->hw_features = NETIF_F_HW_TC | NETIF_F_RXCSUM;
	ndev->features = NETIF_F_HW_TC | NETIF_F_RXCSUM;
	ndev->vlan_features |= NETIF_F_HW_TC | NETIF_F_RXCSUM;

	port = netdev_priv(ndev);
	port->priv = priv;
	port->ndev = ndev;
	port->np = np;
	port->phy_np = phy_np;
	port->phy_mode = mode;
	port->lport_id = lport_id;
	port->bbh_id = bcm6858_lport_to_bbh(lport_id);
	port->phy_addr = phy_addr;
	port->is_10g = is_10g;
	port->mdi_pair_swap = mdi_pair_swap;
	spin_lock_init(&port->mib_lock);
	u64_stats_init(&port->rx_stats.syncp);
	for (ret = 0; ret < (int)BCM6858_RX_RSS_QUADS; ret++)
		u64_stats_init(&port->rx_rss_stats[ret].syncp);
	u64_stats_init(&port->tx_stats.syncp);
	u64_stats_init(&port->pon_offload_rx_stats.syncp);

	bcm6858_assign_mac(priv, ndev, np, mac_inc);
	netif_carrier_off(ndev);

	ret = register_netdev(ndev);
	if (ret) {
		free_netdev(ndev);
		return ret;
	}
	/* Avoid OpenWrt default NETIF_F_GRO_FRAGLIST on XRDP bridged/routed ports */
	ndev->features &= ~NETIF_F_GRO_FRAGLIST;
	ndev->wanted_features &= ~NETIF_F_GRO_FRAGLIST;

	priv->ports[lport_id] = port;
	priv->active_port_mask |= BIT(lport_id);
	bcm6858_write_smac_slot(priv, (u8)lport_id, ndev->dev_addr);

	dev_info(priv->dev,
		 "registered %s (LPORT %u -> BBH %u, %s, MDIO 0x%02x, MAC %pM)\n",
		 ndev->name, port->lport_id, port->bbh_id,
		 is_10g ? "10G XFI BCM84891L" : "1G QEGPHY",
		 port->phy_addr, ndev->dev_addr);
	return 0;
}

static int bcm6858_register_ports(struct bcm6858_xrdp_priv *priv)
{
	struct device_node *ports_np, *child;
	bool mdi_swap_10g = false;
	u8 addr_10g = BCM6858_BCM84891L_MDIO_ADDR;
	int registered = 0, ret;
	unsigned int i;

	ports_np = of_get_child_by_name(priv->dev->of_node, "ports");
	if (ports_np) {
		for_each_available_child_of_node(ports_np, child) {
			u32 lport_id = 0, phy_addr = 0;
			const char *label = "eth%d";
			struct device_node *phy_np;
			phy_interface_t mode = PHY_INTERFACE_MODE_GMII;
			bool is_10g, mdi_swap;

			if (of_property_read_u32(child, "reg", &lport_id))
				continue;
			of_property_read_string(child, "label", &label);
			of_get_phy_mode(child, &mode);
			phy_np = of_parse_phandle(child, "phy-handle", 0);
			if (phy_np)
				of_property_read_u32(phy_np, "reg", &phy_addr);
			is_10g = (lport_id == 4U) ||
				 (mode == PHY_INTERFACE_MODE_10GBASER) ||
				 (mode == PHY_INTERFACE_MODE_USXGMII);
			mdi_swap = of_property_read_bool(child, "brcm,mdi-pair-swap") ||
				   (phy_np && of_property_read_bool(phy_np, "brcm,mdi-pair-swap"));
			if (is_10g) {
				if (phy_addr)
					addr_10g = (u8)phy_addr;
				mdi_swap_10g = mdi_swap;
			}

			ret = bcm6858_register_lan_port(priv, label, lport_id,
							phy_addr ? phy_addr :
							(is_10g ? addr_10g : lport_id + 1U),
							mode, is_10g, mdi_swap,
							child, is_10g ? NULL : phy_np,
							registered);
			of_node_put(phy_np);
			if (ret) {
				of_node_put(child);
				of_node_put(ports_np);
				return ret;
			}
			registered++;
		}
		of_node_put(ports_np);
	}

	if (!registered) {
		for (i = 0; i < ARRAY_SIZE(bcm6858_default_ports); i++) {
			const struct bcm6858_port_def *d = &bcm6858_default_ports[i];

			ret = bcm6858_register_lan_port(priv, d->label,
							d->lport_id, d->phy_addr,
							d->mode, d->is_10g,
							d->is_10g, NULL, NULL,
							d->mac_inc);
			if (ret)
				return ret;
			if (d->is_10g)
				mdi_swap_10g = true;
		}
	}

	/* Bring up external BCM84891L B0 (degrades gracefully if FW absent) */
	(void)bcm6858_bcm84891l_init(priv, addr_10g, mdi_swap_10g);
	return 0;
}

static int bcm6858_register_pon_port(struct bcm6858_xrdp_priv *priv)
{
	struct net_device *ndev;
	struct bcm6858_port *port;
	int ret;

	ndev = alloc_etherdev(sizeof(*port));
	if (!ndev)
		return -ENOMEM;

	SET_NETDEV_DEV(ndev, priv->dev);
	strscpy(ndev->name, "pon0", IFNAMSIZ);
	ndev->netdev_ops = &bcm6858_netdev_ops;
	ndev->ethtool_ops = &bcm6858_ethtool_ops;
	ndev->min_mtu = ETH_ZLEN;
	ndev->max_mtu = BCM6858_PON_MAX_MTU;
	/*
	 * Do NOT advertise NETIF_F_HW_CSUM or NETIF_F_SG: XRDP has no hardware
	 * TX checksum engine, and software skb_copy_and_csum_bits() directly
	 * into MEMREMAP_WC FPM DDR causes a 5.2x Cortex-A53 store-buffer stall
	 * (611 Mbps vs 3.17 Gbps on 10G eth3). Letting Linux compute L4 csum
	 * in L1 cache during copy_from_iter keeps GSO enabled and feeds linear
	 * skbs into SIMD memcpy -> WC FPM DDR at multi-Gbps with ~0 Retr!
	 */
	ndev->hw_features = NETIF_F_HW_TC | NETIF_F_RXCSUM;
	ndev->features = NETIF_F_HW_TC | NETIF_F_RXCSUM;
	ndev->vlan_features |= NETIF_F_HW_TC | NETIF_F_RXCSUM;

	port = netdev_priv(ndev);
	port->priv = priv;
	port->ndev = ndev;
	port->lport_id = BCM6858_PORT_PON;
	port->bbh_id = BCM6858_WAN_BBH_ID;
	port->is_pon = true;
	spin_lock_init(&port->mib_lock);
	u64_stats_init(&port->rx_stats.syncp);
	for (ret = 0; ret < (int)BCM6858_RX_RSS_QUADS; ret++)
		u64_stats_init(&port->rx_rss_stats[ret].syncp);
	u64_stats_init(&port->tx_stats.syncp);
	u64_stats_init(&port->pon_offload_rx_stats.syncp);

	if (!priv->has_base_mac && priv->ports[0] &&
	    is_valid_ether_addr(priv->ports[0]->ndev->dev_addr)) {
		memcpy(priv->base_mac, priv->ports[0]->ndev->dev_addr, ETH_ALEN);
		priv->has_base_mac = true;
	}
	/* eth0..eth3 occupy base_mac + 0..3; inc=3 yields base_mac + 4 */
	bcm6858_assign_mac(priv, ndev, NULL, 3);
	netif_carrier_off(ndev);

	ret = register_netdev(ndev);
	if (ret) {
		free_netdev(ndev);
		return ret;
	}
	ndev->features &= ~NETIF_F_GRO_FRAGLIST;
	ndev->wanted_features &= ~NETIF_F_GRO_FRAGLIST;

	priv->ports[BCM6858_PORT_PON] = port;
	priv->active_port_mask |= BIT(BCM6858_PORT_PON);
	bcm6858_write_smac_slot(priv, BCM6858_PORT_PON, ndev->dev_addr);
	return 0;
}

static void bcm6858_unregister_ports(struct bcm6858_xrdp_priv *priv)
{
	u32 i;

	for (i = 0; i < BCM6858_MAX_PORTS; i++) {
		if (!priv->ports[i])
			continue;
		unregister_netdev(priv->ports[i]->ndev);
		free_netdev(priv->ports[i]->ndev);
		priv->ports[i] = NULL;
	}
}

static void __iomem *bcm6858_map_named_or_phys(struct platform_device *pdev,
					       const char *name,
					       phys_addr_t phys, size_t size,
					       bool wc)
{
	struct resource *res = platform_get_resource_byname(pdev, IORESOURCE_MEM,
							    name);
	phys_addr_t base = res ? res->start : phys;
	size_t len = res ? resource_size(res) : size;

	if (wc)
		return devm_ioremap_wc(&pdev->dev, base, len);
	return devm_ioremap(&pdev->dev, base, len);
}

/* ------------------------------------------------------------------
 * Sysfs (/sys/kernel/bcm6856_xrdp/) & Debugfs (/sys/kernel/debug/xrdp/)
 * ABI-compatible with bcm6856_xrdp for userspace offload/QoS/LuCI tooling
 * ------------------------------------------------------------------ */

static int bcm6858_sbpm_status_show(struct seq_file *s, void *unused)
{
	struct bcm6858_xrdp_priv *priv = s->private;
	void __iomem *sbpm = bcm6858_sbpm_regs(priv);

	seq_printf(s, "GL_BAC:        0x%08x\n",
		   readl_relaxed(sbpm + BCM6858_SBPM_GL_BAC));
	seq_printf(s, "ALLOC_RPLY:    0x%08x\n",
		   readl_relaxed(sbpm + BCM6858_SBPM_ALLOC_STAT));
	seq_printf(s, "LINK_RPLY:     0x%08x\n",
		   readl_relaxed(sbpm + BCM6858_SBPM_LINK_STAT));
	seq_printf(s, "NEXT_RPLY:     0x%08x\n",
		   readl_relaxed(sbpm + BCM6858_SBPM_NEXT_STAT));
	seq_printf(s, "FREE_RPLY:     0x%08x\n",
		   readl_relaxed(sbpm + BCM6858_SBPM_FREE_STAT));
	seq_printf(s, "ISR:           0x%08x\n",
		   readl_relaxed(sbpm + BCM6858_SBPM_ISR));
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(bcm6858_sbpm_status);

static int bcm6858_ports_status_show(struct seq_file *s, void *unused)
{
	static const u32 port_order[] = { 6, 4, 2, 1, 0 };
	struct bcm6858_xrdp_priv *priv = s->private;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(port_order); i++) {
		u32 p = port_order[i];
		struct bcm6858_port *port = priv->ports[p];
		struct rtnl_link_stats64 st = {};

		if (!port)
			continue;
		bcm6858_ndo_get_stats64(port->ndev, &st);
		seq_printf(s, "[port %u / %s] open=%d link=%d speed=%d duplex=%d flags=0x%x\n",
			   p, port->ndev->name, port->opened, port->link,
			   port->speed, port->duplex, port->ndev->flags);
		if (!port->is_pon) {
			bool c1 = READ_ONCE(priv->tx_core1_active) && priv->tx_c1_mem;
			u8 hw_seq = readb_relaxed((c1 ? priv->tx_c1_mem + BCM6858_C1_LAN_SEQ :
							priv->rnr_mem0 + BCM6858_BBH_TX_SEQ) + p * 8U);
			u8 sw_cnt = readb_relaxed((c1 ? priv->tx_c1_mem + 0x0080U :
							priv->rnr_mem0 + BCM6858_BBH_HOST_TX_CNT) + p);
			u8 fp_cnt = readb_relaxed((c1 ? priv->tx_c1_mem + 0x0108U :
							priv->rnr_mem0 + BCM6858_BBH_FP_TX_CNT) + p);

			seq_printf(s, "  tx_seq sw=%u fp=%u hw=%u out=%u\n",
				   sw_cnt, fp_cnt, hw_seq,
				   (u8)((sw_cnt + fp_cnt) - hw_seq));
		}
		seq_printf(s, "  SW RX pkts=%llu bytes=%llu drop=%llu err=%llu\n",
			   st.rx_packets, st.rx_bytes, st.rx_dropped, st.rx_errors);
		seq_printf(s, "  SW TX pkts=%llu bytes=%llu drop=%llu err=%llu\n",
			   st.tx_packets, st.tx_bytes, st.tx_dropped, st.tx_errors);
		if (port->is_10g && priv->xgphy.fw_ready) {
			long phy_mc = 0;
			u16 snr[4] = {};

			if (!bcm6858_bcm84891l_read_temp_mc(priv, &phy_mc)) {
				seq_printf(s, "  10G PHY (BCM84891L): temp=%ld.%01ldC",
					   phy_mc / 1000L, abs(phy_mc % 1000L) / 100L);
				if (port->link && !bcm6858_bcm84891l_read_snr(priv, snr))
					seq_printf(s, " snr=%u.%u/%u.%u/%u.%u/%u.%udB",
						   snr[0] / 10U, snr[0] % 10U,
						   snr[1] / 10U, snr[1] % 10U,
						   snr[2] / 10U, snr[2] % 10U,
						   snr[3] / 10U, snr[3] % 10U);
				seq_printf(s, "\n");
			}
		}
	}
	seq_printf(s, "\nrx_idx=%u use_rx_irq=%d irq=%d irq_cnt=%llu irq1=%d irq1_cnt=%llu rx_c3_active=%d rx_c3_pkts=%llu open_mask=0x%x\n",
		   priv->rx_idx, priv->use_rx_irq ? 1 : 0, priv->rx_irq,
		   priv->rx_irq_count, priv->rx_rss[0].irq,
		   priv->rx_rss[0].irq_count,
		   READ_ONCE(priv->rx_c3_active) ? 1 : 0, priv->rx_c3_pkts,
		   priv->open_ports_mask);
	{
		u32 rx_quads_mask = (READ_ONCE(priv->rx_c3_active) ? BIT(0) : 0U) |
				    (READ_ONCE(priv->rx_rss[0].active) ? BIT(1) : 0U) |
				    (READ_ONCE(priv->rx_rss[1].active) ? BIT(2) : 0U) |
				    (READ_ONCE(priv->rx_rss[2].active) ? BIT(3) : 0U);
		u32 fp10g_en = 0U, fp10g_eth3_pkts = 0U, fp10g_pon0_pkts = 0U;
		u32 fp10g_eth3_bytes = 0U, fp10g_pon0_bytes = 0U;
		u32 fp10g_hits = 0U, fp10g_slow = 0U;
		unsigned long flags;

		spin_lock_irqsave(&priv->fp10g_lock, flags);
		if (priv->fp10g_en && priv->c10_mem) {
			fp10g_en = 1U;
			fp10g_eth3_pkts = bcm6858_be32_read(priv->c10_mem + 0x0014U);
			fp10g_pon0_pkts = bcm6858_be32_read(priv->c10_mem + 0x0018U);
			fp10g_eth3_bytes = bcm6858_be32_read(priv->c10_mem + 0x001cU);
			fp10g_pon0_bytes = bcm6858_be32_read(priv->c10_mem + 0x0020U);
			fp10g_hits = bcm6858_be32_read(priv->c10_mem + 0x0024U);
			fp10g_slow = bcm6858_be32_read(priv->c10_mem + 0x0028U);
		}
		spin_unlock_irqrestore(&priv->fp10g_lock, flags);

		seq_printf(s, "rx_quads_mask=0x%x rx_c3_pkts=%llu rx_c7_pkts=%llu rx_c11_pkts=%llu rx_c15_pkts=%llu\n",
			   rx_quads_mask, priv->rx_c3_pkts,
			   priv->rx_rss[0].pkts, priv->rx_rss[1].pkts,
			   priv->rx_rss[2].pkts);
		seq_printf(s, "rx_irqs=%d/%d/%d/%d rx_irq_cnts=%llu/%llu/%llu/%llu\n",
			   priv->rx_irq, priv->rx_rss[0].irq,
			   priv->rx_rss[1].irq, priv->rx_rss[2].irq,
			   priv->rx_irq_count, priv->rx_rss[0].irq_count,
			   priv->rx_rss[1].irq_count, priv->rx_rss[2].irq_count);
		seq_printf(s, "fp10g_core10=%u fp10g_eth3_pkts=%u fp10g_pon0_pkts=%u fp10g_eth3_bytes=%u fp10g_pon0_bytes=%u fp10g_hits=%u fp10g_slow=%u\n",
			   fp10g_en, fp10g_eth3_pkts, fp10g_pon0_pkts,
			   fp10g_eth3_bytes, fp10g_pon0_bytes,
			   fp10g_hits, fp10g_slow);
	}
	seq_printf(s, "tx_ring_active=%d tx_core1=%d tx_prod=%u tx_cons=0x%04x fpm_tx_ready=%d fpm_phys=%pa fpm_pkts=%llu fpm_fail=%llu sbpm_pkts=%llu\n",
		   priv->tx_ring_active ? 1 : 0,
		   READ_ONCE(priv->tx_core1_active) ? 1 : 0,
		   priv->tx_ring_prod & 63U,
		   bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_TX_RING_CONS),
		   priv->fpm_tx_ready ? 1 : 0, &priv->fpm_phys,
		   priv->fpm_tx_pkts, priv->fpm_tx_alloc_fail,
		   priv->sbpm_tx_pkts);
	if (priv->led_ctrl) {
		void __iomem *lc = priv->led_ctrl;

		seq_printf(s, "led_ctrl: glb=0x%08x mask=0x%08x hw_en=0x%08x brt0=0x%08x hw_pol=0x%08x par_pol=0x%08x hw_sts=0x%08x p_out=0x%08x\n",
			   readl_relaxed(lc + BCM6858_LED_GLB_CTRL),
			   readl_relaxed(lc + BCM6858_LED_MASK),
			   readl_relaxed(lc + BCM6858_LED_HW_EN),
			   readl_relaxed(lc + BCM6858_LED_BRIGHT_CTRL(0)),
			   readl_relaxed(lc + BCM6858_LED_HW_POLARITY),
			   readl_relaxed(lc + BCM6858_LED_PAR_POLARITY),
			   readl_relaxed(lc + BCM6858_LED_HW_STATUS),
			   readl_relaxed(lc + BCM6858_LED_P_OUT_STATUS));
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(bcm6858_ports_status);

static int bcm6858_led_debug_show(struct seq_file *s, void *unused)
{
	struct bcm6858_xrdp_priv *priv = s->private;
	u32 p, reg;

	if (priv->led_ctrl) {
		void __iomem *lc = priv->led_ctrl;

		seq_printf(s, "LED_CTRL(0xff800800):\n");
		seq_printf(s, "  0x00 glb=0x%08x  0x04 mask=0x%08x  0x08 hwen=0x%08x  0x0c ssel=0x%08x\n",
			   readl_relaxed(lc + 0x00U), readl_relaxed(lc + 0x04U),
			   readl_relaxed(lc + 0x08U), readl_relaxed(lc + 0x0cU));
		seq_printf(s, "  0x10 fr1=0x%08x  0x14 fr2=0x%08x  0x20 brt0=0x%08x  0x30 pwr=0x%08x\n",
			   readl_relaxed(lc + 0x10U), readl_relaxed(lc + 0x14U),
			   readl_relaxed(lc + 0x20U), readl_relaxed(lc + 0x30U));
		seq_printf(s, "  0xb4 hpol=0x%08x 0xb8 swdat=0x%08x 0xbc swpol=0x%08x 0xc0 ppol=0x%08x\n",
			   readl_relaxed(lc + 0xb4U), readl_relaxed(lc + 0xb8U),
			   readl_relaxed(lc + 0xbcU), readl_relaxed(lc + 0xc0U));
		seq_printf(s, "  0xc4 spol=0x%08x 0xc8 hsts=0x%08x  0xcc fsts=0x%08x  0xd0 fbrt=0x%08x\n",
			   readl_relaxed(lc + 0xc4U), readl_relaxed(lc + 0xc8U),
			   readl_relaxed(lc + 0xccU), readl_relaxed(lc + 0xd0U));
		seq_printf(s, "  0xd4 pout=0x%08x 0xd8 sout=0x%08x\n",
			   readl_relaxed(lc + 0xd4U), readl_relaxed(lc + 0xd8U));
	}
	if (priv->gpio) {
		seq_printf(s, "GPIO(0xff800500): dir1=0x%08x dir2=0x%08x dat1=0x%08x dat2=0x%08x\n",
			   readl_relaxed(priv->gpio + BCM6858_GPIO_DIR(1)),
			   readl_relaxed(priv->gpio + BCM6858_GPIO_DIR(2)),
			   readl_relaxed(priv->gpio + BCM6858_GPIO_DATA(1)),
			   readl_relaxed(priv->gpio + BCM6858_GPIO_DATA(2)));
	}
	if (priv->lport) {
		void __iomem *ctrl = priv->lport + BCM6858_LPORT_CTRL;

		seq_printf(s, "LPORT_LED: blink=0x%08x serial=0x%08x\n",
			   readl_relaxed(ctrl + BCM6858_LPORT_CTRL_LED_BLINK),
			   readl_relaxed(ctrl + BCM6858_LPORT_CTRL_LED_SERIAL));
		for (p = 0; p < 3U; p++) {
			void __iomem *led = priv->lport + BCM6858_LPORT_LED_BASE +
					    p * BCM6858_LPORT_LED_STRIDE;

			seq_printf(s, "  p%u: cntrl=0x%08x sel=0x%08x enc=0x%08x\n",
				   p, readl_relaxed(led + 0x00U),
				   readl_relaxed(led + 0x04U),
				   readl_relaxed(led + 0x08U));
		}
	}
	if (priv->xgphy.present) {
		seq_printf(s, "BCM84891L(0x%02x) MMD1 LED regs:\n", priv->xgphy.addr);
		for (reg = 0xa82cU; reg <= 0xa83fU; reg++) {
			int v = bcm6858_mdio_read_c45(&priv->mdio, priv->xgphy.addr,
						      MDIO_MMD_PMAPMD, reg);
			seq_printf(s, "  1.0x%04x=0x%04x%s", reg, v & 0xffff,
				   (((reg - 0xa82cU) & 3U) == 3U) ? "\n" : "");
		}
		if (((0xa83fU - 0xa82cU + 1U) & 3U) != 0U)
			seq_printf(s, "\n");
		for (reg = 0xa8efU; reg <= 0xa8f4U; reg++) {
			int v = bcm6858_mdio_read_c45(&priv->mdio, priv->xgphy.addr,
						      MDIO_MMD_PMAPMD, reg);
			seq_printf(s, "  1.0x%04x=0x%04x", reg, v & 0xffff);
		}
		seq_printf(s, "\n  30.0x400d=0x%04x 30.0x4011=0x%04x 30.0x4021=0x%04x\n",
			   bcm6858_mdio_read_c45(&priv->mdio, priv->xgphy.addr, 30, 0x400dU) & 0xffff,
			   bcm6858_mdio_read_c45(&priv->mdio, priv->xgphy.addr, 30, 0x4011U) & 0xffff,
			   bcm6858_mdio_read_c45(&priv->mdio, priv->xgphy.addr, 30, 0x4021U) & 0xffff);
	}
	return 0;
}

DEFINE_SHOW_ATTRIBUTE(bcm6858_led_debug);

static int bcm6858_rx_debug_show(struct seq_file *s, void *unused)
{
	struct bcm6858_xrdp_priv *priv = s->private;
	void __iomem *disp = priv->xrdp + BCM6858_XRDP_DSPTCHR;
	void __iomem *sdma1 = priv->xrdp + BCM6858_XRDP_DMA(3);
	void __iomem *uslv = bcm6858_ubus_slv(priv);
	void __iomem *sbpm = bcm6858_sbpm_regs(priv);
	unsigned int i;
	u32 pending = 0;

	seq_printf(s, "UBUS_SLV: isr=0x%08x ism=0x%08x ier=0x%08x sw_ier=0x%08x\n",
		   readl_relaxed(uslv + BCM6858_UBUS_SLV_ISR),
		   readl_relaxed(uslv + BCM6858_UBUS_SLV_ISM),
		   readl_relaxed(uslv + BCM6858_UBUS_SLV_IER),
		   priv->ier_mask);
	seq_printf(s, "SBPM: gl_bac=%u ug0_bac=%u ug1_bac=%u bac_max=%u ug_sts=0x%08x isr=0x%08x\n",
		   readl_relaxed(sbpm + BCM6858_SBPM_GL_BAC),
		   readl_relaxed(sbpm + BCM6858_SBPM_UG0_BAC),
		   readl_relaxed(sbpm + BCM6858_SBPM_UG1_BAC),
		   readl_relaxed(sbpm + BCM6858_SBPM_UG_BAC_MAX),
		   readl_relaxed(sbpm + BCM6858_SBPM_UG_STATUS),
		   readl_relaxed(sbpm + BCM6858_SBPM_ISR));
	seq_printf(s, "DSPTCHR: reordr=0x%08x vq_en=0x%08x cngs_sts=0x%08x dbg0=0x%08x cmn=%u/%u grnt=%u/%u fll=%u egrs=%u\n",
		   readl_relaxed(disp + BCM6858_DSPTCHR_REORDR_CFG),
		   readl_relaxed(disp + BCM6858_DSPTCHR_VQ_EN),
		   readl_relaxed(disp + 0x0188U),
		   readl_relaxed(disp + 0x09c0U),
		   readl_relaxed(disp + 0x04d4U), readl_relaxed(disp + 0x04d0U),
		   readl_relaxed(disp + 0x04dcU), readl_relaxed(disp + 0x04d8U),
		   readl_relaxed(disp + 0x2720U), readl_relaxed(disp + 0x0638U));

	for (i = 0; i < BCM6858_BBH_RX_RING_ENTRIES; i++) {
		if (bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_RX_RING +
				      i * 16U + 4U))
			pending++;
	}
	seq_printf(s, "RX_RING: idx=%u synced=%d pending=%u/64\n",
		   priv->rx_idx, priv->rx_synced ? 1 : 0, pending);

	for (i = 0; i < ARRAY_SIZE(bcm6858_lan_hw); i++) {
		const struct bcm6858_lan_hw_cfg *hw = &bcm6858_lan_hw[i];
		void __iomem *rx = bcm6858_bbh_rx(priv, hw->bbh);
		void __iomem *xlif = priv->xrdp + BCM6858_XRDP_XLIF(hw->lport);
		void __iomem *mab = priv->lport +
			((hw->lport < 4U) ? BCM6858_LPORT_MAB_Q0 :
					    BCM6858_LPORT_MAB_Q1);
		u32 viq = hw->lport;
		u32 qlim = readl_relaxed(disp + BCM6858_DSPTCHR_Q_LIMITS(viq));
		u32 qh = readl_relaxed(disp + BCM6858_DSPTCHR_QDES_HEAD(viq));
		u32 qcnt = readl_relaxed(disp + BCM6858_DSPTCHR_QDES_HEAD(viq) + 0x08U);
		u32 qt = readl_relaxed(disp + BCM6858_DSPTCHR_QDES_HEAD(viq) + 0x0cU);
		u32 sbn_vld = 0, j;

		for (j = 0; j < 16U; j++) {
			if (readl_relaxed(rx + 0x240U + j * 4U) & BIT(16))
				sbn_vld++;
		}

		seq_printf(s, "\n[lport %u bbh %u slot %u viq %u] sbnfifo=%u/16\n",
			   hw->lport, hw->bbh, hw->dma_slot, viq, sbn_vld);
		seq_printf(s, "  BBH_RX: en=0x%x inpkt=%u short=%u long=%u crc=%u dispcong=%u nosbpm=%u nosdma=%u err104=%u err108=%u err134=%u err13c=%u\n",
			   readl_relaxed(rx + BCM6858_BBH_RX_ENABLE),
			   readl_relaxed(rx + BCM6858_BBH_RX_PM_INPKT),
			   readl_relaxed(rx + BCM6858_BBH_RX_PM_TOOSHORT),
			   readl_relaxed(rx + BCM6858_BBH_RX_PM_TOOLONG),
			   readl_relaxed(rx + BCM6858_BBH_RX_PM_CRCERROR),
			   readl_relaxed(rx + BCM6858_BBH_RX_PM_DISPCONG),
			   readl_relaxed(rx + BCM6858_BBH_RX_PM_NOSBPMSBN),
			   readl_relaxed(rx + BCM6858_BBH_RX_PM_NOSDMACD),
			   readl_relaxed(rx + 0x104U),
			   readl_relaxed(rx + 0x108U),
			   readl_relaxed(rx + 0x134U),
			   readl_relaxed(rx + 0x13cU));
		seq_printf(s, "  BBH_DBG: ibuw=0x%x bbuw=0x%x cfuw=0x%x ack=0x%x cohr=0x%x dbgvec=0x%08x ufuw=0x%x crdt=0x%x sdmacnt=0x%x cmfuw=0x%x drop=0x%08x\n",
			   readl_relaxed(rx + 0x218U),
			   readl_relaxed(rx + 0x21cU),
			   readl_relaxed(rx + 0x220U),
			   readl_relaxed(rx + 0x224U),
			   readl_relaxed(rx + 0x228U),
			   readl_relaxed(rx + 0x22cU),
			   readl_relaxed(rx + 0x230U),
			   readl_relaxed(rx + 0x234U),
			   readl_relaxed(rx + 0x238U),
			   readl_relaxed(rx + 0x23cU),
			   readl_relaxed(rx + 0x2a4U));
		seq_printf(s, "  SDMA1: req_rx=%u req_tx=%u  DSPTCHR_VIQ: qlim=0x%08x(crdt=%u) h=%u t=%u cnt=%u\n",
			   readl_relaxed(sdma1 + 0x100U + 4U * hw->dma_slot) & 0x3fU,
			   readl_relaxed(sdma1 + 0x130U + 4U * hw->dma_slot) & 0x3fU,
			   qlim, qlim >> 20, qh & 0x3ffU, qt & 0x3ffU, qcnt);
		seq_printf(s, "  XLIF: dis=%u oflw=%u err=%u rcrd=0x%x scrd=0x%x  MAB_CNTRL=0x%08x\n",
			   readl_relaxed(xlif + BCM6858_XLIF_RX_IF_DIS),
			   readl_relaxed(xlif + 0x04U),
			   readl_relaxed(xlif + 0x08U),
			   readl_relaxed(xlif + 0x44U),
			   readl_relaxed(xlif + BCM6858_XLIF_SET_CREDITS),
			   readl_relaxed(mab + BCM6858_MAB_CNTRL));
	}

	if (priv->wan_bbh) {
		void __iomem *rxw = priv->wan_bbh + 0x2000U;
		void __iomem *sdma0 = priv->xrdp + BCM6858_XRDP_DMA(2);
		u32 viq = BCM6858_WAN_BBH_ID;
		u32 qlim = readl_relaxed(disp + BCM6858_DSPTCHR_Q_LIMITS(viq));
		u32 qh = readl_relaxed(disp + BCM6858_DSPTCHR_QDES_HEAD(viq));
		u32 qcnt = readl_relaxed(disp + BCM6858_DSPTCHR_QDES_HEAD(viq) + 0x08U);
		u32 qt = readl_relaxed(disp + BCM6858_DSPTCHR_QDES_HEAD(viq) + 0x0cU);
		u32 sbn_vld = 0, j;

		for (j = 0; j < 16U; j++) {
			if (readl_relaxed(rxw + 0x240U + j * 4U) & BIT(16))
				sbn_vld++;
		}
		seq_printf(s, "\n[wan pon bbh 8 slot 4 viq 8] sbnfifo=%u/16 mode=%u\n",
			   sbn_vld, priv->pon_mode);
		seq_printf(s, "  BBH_RX_WAN: en=0x%x mm=0x%x inpkt=%u short=%u long=%u crc=%u dispcong=%u nosbpm=%u nosdma=%u epontype=%u runt=%u\n",
			   readl_relaxed(rxw + BCM6858_BBH_RX_ENABLE),
			   readl_relaxed(rxw + BCM6858_BBH_RX_MACMODE),
			   readl_relaxed(rxw + 0x100U),
			   readl_relaxed(rxw + 0x10cU),
			   readl_relaxed(rxw + 0x110U),
			   readl_relaxed(rxw + 0x114U),
			   readl_relaxed(rxw + 0x11cU),
			   readl_relaxed(rxw + 0x124U),
			   readl_relaxed(rxw + 0x12cU),
			   readl_relaxed(rxw + 0x144U),
			   readl_relaxed(rxw + 0x148U));
		seq_printf(s, "  BBH_DBG: ibuw=0x%x bbuw=0x%x cfuw=0x%x ack=0x%x cohr=0x%x dbgvec=0x%08x ufuw=0x%x crdt=0x%x sdmacnt=0x%x cmfuw=0x%x drop=0x%08x\n",
			   readl_relaxed(rxw + 0x218U),
			   readl_relaxed(rxw + 0x21cU),
			   readl_relaxed(rxw + 0x220U),
			   readl_relaxed(rxw + 0x224U),
			   readl_relaxed(rxw + 0x228U),
			   readl_relaxed(rxw + 0x22cU),
			   readl_relaxed(rxw + 0x230U),
			   readl_relaxed(rxw + 0x234U),
			   readl_relaxed(rxw + 0x238U),
			   readl_relaxed(rxw + 0x23cU),
			   readl_relaxed(rxw + 0x2a4U));
		seq_printf(s, "  SDMA0[4]: req_rx=%u req_tx=%u  DSPTCHR_VIQ: qlim=0x%08x(crdt=%u) h=%u t=%u cnt=%u\n",
			   readl_relaxed(sdma0 + 0x110U + 4U * 4U) & 0x3fU,
			   readl_relaxed(sdma0 + 0x130U + 4U * 4U) & 0x3fU,
			   qlim, qlim >> 20, qh & 0x3ffU, qt & 0x3ffU, qcnt);
		{
			void __iomem *txw = priv->wan_bbh;
			void __iomem *dma0 = priv->xrdp + BCM6858_XRDP_DMA(0);
			u8 c1_seq = 0, c1_hcnt = 0, c1_fpcnt = 0, c1_mode = 0;

			if (priv->tx_core1_active && priv->tx_c1_mem) {
				c1_seq = readb_relaxed(priv->tx_c1_mem + BCM6858_C1_WAN_SEQ);
				c1_hcnt = readb_relaxed(priv->tx_c1_mem + BCM6858_C1_WAN_HOST_CNT);
				c1_fpcnt = readb_relaxed(priv->tx_c1_mem + BCM6858_C1_WAN_FP_CNT);
				c1_mode = readb_relaxed(priv->tx_c1_mem + BCM6858_C1_PON_CFG + 3U);
			}
			seq_printf(s, "  BBH_TX_WAN: mac=%u bb1=0x%08x bb2=0x%08x dma=0x%08x sdma=0x%08x dfifo=0x%08x epn=0x%x pde=%u sts1=0x%x/%x sts2=0x%x/%x q2rnr0=0x%x pd0=0x%x/%x\n",
				   readl_relaxed(txw + BCM6858_BBH_TX_MACTYPE),
				   readl_relaxed(txw + BCM6858_BBH_TX_BBCFG_1),
				   readl_relaxed(txw + BCM6858_BBH_TX_BBCFG_2),
				   readl_relaxed(txw + BCM6858_BBH_TX_DMACFG),
				   readl_relaxed(txw + BCM6858_BBH_TX_SDMACFG),
				   readl_relaxed(txw + BCM6858_BBH_TX_DFIFOCTRL),
				   readl_relaxed(txw + BCM6858_BBH_TX_WAN_EPNCFG),
				   readl_relaxed(txw + BCM6858_BBH_TX_WAN_PDEMPTY),
				   readl_relaxed(txw + BCM6858_BBH_TX_WAN_STSRNRCFG_1(0)),
				   readl_relaxed(txw + BCM6858_BBH_TX_WAN_STSRNRCFG_1(1)),
				   readl_relaxed(txw + BCM6858_BBH_TX_WAN_STSRNRCFG_2(0)),
				   readl_relaxed(txw + BCM6858_BBH_TX_WAN_STSRNRCFG_2(1)),
				   readl_relaxed(txw + BCM6858_BBH_TX_Q2RNR),
				   readl_relaxed(txw + BCM6858_BBH_TX_WAN_PDBASE),
				   readl_relaxed(txw + BCM6858_BBH_TX_WAN_PDSIZE));
			seq_printf(s, "  BBH_TX_CNT: srampd=%u ddrpd=%u pddrop=%u stscnt=%u stsdrop=%u msgcnt=%u msgdrop=%u gnull=%u flush=%u lenerr=%u srampkt=%u ddrpkt=%u sramB=%u ddrB=%u\n",
				   readl_relaxed(txw + BCM6858_BBH_TX_DBG_SRAMPD),
				   readl_relaxed(txw + BCM6858_BBH_TX_DBG_DDRPD),
				   readl_relaxed(txw + BCM6858_BBH_TX_DBG_PDDROP) & 0xffffU,
				   readl_relaxed(txw + BCM6858_BBH_TX_DBG_STSCNT),
				   readl_relaxed(txw + BCM6858_BBH_TX_DBG_STSDROP) & 0xffffU,
				   readl_relaxed(txw + BCM6858_BBH_TX_DBG_MSGCNT),
				   readl_relaxed(txw + BCM6858_BBH_TX_DBG_MSGDROP) & 0xffffU,
				   readl_relaxed(txw + BCM6858_BBH_TX_DBG_GETNEXTNULL) & 0xffffU,
				   readl_relaxed(txw + BCM6858_BBH_TX_DBG_FLUSHPKTS) & 0xffffU,
				   readl_relaxed(txw + BCM6858_BBH_TX_DBG_LENERR) & 0xffffU,
				   readl_relaxed(txw + BCM6858_BBH_TX_DBG_SRAMPKT),
				   readl_relaxed(txw + BCM6858_BBH_TX_DBG_DDRPKT),
				   readl_relaxed(txw + BCM6858_BBH_TX_DBG_SRAMBYTE),
				   readl_relaxed(txw + BCM6858_BBH_TX_DBG_DDRBYTE));
			seq_printf(s, "  DMA0[4]: req_rx=%u req_tx=%u  C1_WAN[0]: seq=%u hcnt=%u fpcnt=%u mode=%u\n",
				   readl_relaxed(dma0 + 0x110U + 4U * 4U) & 0x3fU,
				   readl_relaxed(dma0 + 0x130U + 4U * 4U) & 0x3fU,
				   c1_seq, c1_hcnt, c1_fpcnt, c1_mode);
		}
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(bcm6858_rx_debug);

static int bcm6858_runner_status_show(struct seq_file *s, void *unused)
{
	struct bcm6858_xrdp_priv *priv = s->private;
	void __iomem *disp = priv->xrdp + BCM6858_XRDP_DSPTCHR;

	seq_printf(s, "soc: BCM68580_B0\n");
	seq_printf(s, "fw_loaded: %d\nfw_source: %s\noffload_enabled: %u\n",
		   priv->fw_loaded ? 1 : 0,
		   priv->fw_source[0] ? priv->fw_source : "none",
		   priv->rnr_offload_enabled);
	seq_printf(s, "core0_ctrl: 0x%08x\ncore0_pc: 0x%08x\nfp_dispatch_mask: 0x%08x\n",
		   readl_relaxed(priv->rnr_regs0 + BCM6858_RNR_CFG_GLOBAL_CTRL),
		   readl_relaxed(priv->rnr_regs0 + BCM6858_RNR_CFG_PC_STS),
		   bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_FP_DISPATCH_MASK));
	seq_printf(s, "dsptchr_cmn_pool: %u/%u  grnted_pool: %u/%u  flldes_avail: %u  egrs_size: %u\n",
		   readl_relaxed(disp + 0x04d4U), readl_relaxed(disp + 0x04d0U),
		   readl_relaxed(disp + 0x04dcU), readl_relaxed(disp + 0x04d8U),
		   readl_relaxed(disp + 0x2720U), readl_relaxed(disp + 0x0638U));
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(bcm6858_runner_status);

static ssize_t bcm6858_attached_running_show(struct kobject *kobj,
					     struct kobj_attribute *attr,
					     char *buf)
{
	return sysfs_emit(buf, "0\n");
}
static struct kobj_attribute bcm6858_attr_attached_running =
	__ATTR(attached_running, 0444, bcm6858_attached_running_show, NULL);

static ssize_t bcm6858_fw_loaded_show(struct kobject *kobj,
				      struct kobj_attribute *attr, char *buf)
{
	struct bcm6858_xrdp_priv *priv = READ_ONCE(g_bcm6858_priv);

	if (!priv)
		return -ENODEV;
	return sysfs_emit(buf, "%d\n", priv->fw_loaded ? 1 : 0);
}
static struct kobj_attribute bcm6858_attr_fw_loaded =
	__ATTR(fw_loaded, 0444, bcm6858_fw_loaded_show, NULL);

static ssize_t bcm6858_fw_source_show(struct kobject *kobj,
				      struct kobj_attribute *attr, char *buf)
{
	struct bcm6858_xrdp_priv *priv = READ_ONCE(g_bcm6858_priv);
	char src[sizeof(priv->fw_source)];

	if (!priv)
		return -ENODEV;
	spin_lock_bh(&priv->hw_lock);
	strscpy(src, priv->fw_source, sizeof(src));
	spin_unlock_bh(&priv->hw_lock);
	return sysfs_emit(buf, "%s\n", src[0] ? src : "none");
}
static struct kobj_attribute bcm6858_attr_fw_source =
	__ATTR(fw_source, 0444, bcm6858_fw_source_show, NULL);

static ssize_t bcm6858_offload_enabled_show(struct kobject *kobj,
					    struct kobj_attribute *attr,
					    char *buf)
{
	struct bcm6858_xrdp_priv *priv = READ_ONCE(g_bcm6858_priv);

	if (!priv)
		return -ENODEV;
	return sysfs_emit(buf, "%u\n", READ_ONCE(priv->rnr_offload_enabled));
}

static ssize_t bcm6858_offload_enabled_store(struct kobject *kobj,
					     struct kobj_attribute *attr,
					     const char *buf, size_t count)
{
	u32 val;
	int ret;

	ret = kstrtou32(buf, 0, &val);
	if (ret)
		return ret;
	ret = bcm6858_do_set_fastpath(val != 0U);
	return ret ? ret : count;
}
static struct kobj_attribute bcm6858_attr_offload_enabled =
	__ATTR(offload_enabled, 0644, bcm6858_offload_enabled_show,
	       bcm6858_offload_enabled_store);

static ssize_t bcm6858_poll_interval_ns_show(struct kobject *kobj,
					     struct kobj_attribute *attr,
					     char *buf)
{
	return sysfs_emit(buf, "%llu\n", BCM6858_POLL_FAST_NS);
}
static struct kobj_attribute bcm6858_attr_poll_interval_ns =
	__ATTR(poll_interval_ns, 0444, bcm6858_poll_interval_ns_show, NULL);

static ssize_t bcm6858_core0_ctrl_show(struct kobject *kobj,
				       struct kobj_attribute *attr, char *buf)
{
	struct bcm6858_xrdp_priv *priv = READ_ONCE(g_bcm6858_priv);

	if (!priv || !priv->rnr_regs0)
		return -ENODEV;
	return sysfs_emit(buf, "0x%08x\n",
			  readl_relaxed(priv->rnr_regs0 + BCM6858_RNR_CFG_GLOBAL_CTRL));
}
static struct kobj_attribute bcm6858_attr_core0_ctrl =
	__ATTR(core0_ctrl, 0444, bcm6858_core0_ctrl_show, NULL);

static ssize_t bcm6858_core0_pc_show(struct kobject *kobj,
				     struct kobj_attribute *attr, char *buf)
{
	struct bcm6858_xrdp_priv *priv = READ_ONCE(g_bcm6858_priv);

	if (!priv || !priv->rnr_regs0)
		return -ENODEV;
	return sysfs_emit(buf, "0x%08x\n",
			  readl_relaxed(priv->rnr_regs0 + BCM6858_RNR_CFG_PC_STS));
}
static struct kobj_attribute bcm6858_attr_core0_pc =
	__ATTR(core0_pc, 0444, bcm6858_core0_pc_show, NULL);

static ssize_t bcm6858_fastpath_stats_show(struct kobject *kobj,
					   struct kobj_attribute *attr,
					   char *buf)
{
	struct bcm6858_xrdp_priv *priv = READ_ONCE(g_bcm6858_priv);

	if (!priv || !priv->rnr_mem0)
		return -ENODEV;
	return sysfs_emit(buf,
			  "enable=%u init_done=%u policy=0x%x hits=%u v6_hits=%u freed=%u miss=%u v6_miss=%u nonip=%u fakeip=%u quic_drop=%u vlan=%u pppoe=%u txfull=%u tcam_hits=%u tcam_drop=%u tcam_bypass=%u tcam_direct=%u tcam_qos=%u\n",
			  bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_FP_ENABLE),
			  bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_FP_INIT_DONE),
			  bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_FP_POLICY_FLAGS),
			  bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_FP_STAT_HITS),
			  bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_FP_STAT_V6_HITS),
			  bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_FP_STAT_FREED),
			  bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_FP_STAT_MISS),
			  bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_FP_STAT_V6_MISS),
			  bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_FP_STAT_NONIP),
			  bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_FP_STAT_FAKEIP),
			  bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_FP_STAT_QUIC_DROP),
			  bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_FP_STAT_VLAN),
			  bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_FP_STAT_PPPOE),
			  bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_FP_STAT_TXFULL),
			  bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_FP_STAT_TCAM_HITS),
			  bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_FP_STAT_TCAM_DROP),
			  bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_FP_STAT_TCAM_BYPASS),
			  bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_FP_STAT_TCAM_DIRECT),
			  bcm6858_be32_read(priv->rnr_mem0 + BCM6858_BBH_FP_STAT_TCAM_QOS));
}
static struct kobj_attribute bcm6858_attr_fastpath_stats =
	__ATTR(fastpath_stats, 0444, bcm6858_fastpath_stats_show, NULL);

static ssize_t bcm6858_fp_policy_show(struct kobject *kobj,
				      struct kobj_attribute *attr, char *buf)
{
	struct bcm6858_xrdp_priv *priv = READ_ONCE(g_bcm6858_priv);
	u32 flags;

	if (!priv)
		return -ENODEV;
	spin_lock_bh(&priv->hw_lock);
	flags = priv->fp_policy_flags;
	spin_unlock_bh(&priv->hw_lock);
	return sysfs_emit(buf, "0x%x\n", flags);
}

static ssize_t bcm6858_fp_policy_store(struct kobject *kobj,
				       struct kobj_attribute *attr,
				       const char *buf, size_t count)
{
	struct bcm6858_xrdp_priv *priv = READ_ONCE(g_bcm6858_priv);
	u32 val;
	int ret;

	if (!priv || !priv->rnr_mem0)
		return -ENODEV;
	ret = kstrtou32(buf, 0, &val);
	if (ret)
		return ret;
	val &= (BCM6858_FP_POLICY_FAKEIP_BYPASS |
		BCM6858_FP_POLICY_DROP_QUIC |
		BCM6858_FP_POLICY_IPV6_FP);
	spin_lock_bh(&priv->hw_lock);
	priv->fp_policy_flags = (priv->fp_policy_flags & BCM6858_FP_POLICY_TCAM_EN) | val;
	bcm6858_be32_write(priv->fp_policy_flags,
			   priv->rnr_mem0 + BCM6858_BBH_FP_POLICY_FLAGS);
	wmb();
	spin_unlock_bh(&priv->hw_lock);
	return count;
}
static struct kobj_attribute bcm6858_attr_fp_policy =
	__ATTR(fp_policy, 0644, bcm6858_fp_policy_show, bcm6858_fp_policy_store);

static struct attribute *bcm6858_xrdp_sysfs_attrs[] = {
	&bcm6858_attr_attached_running.attr,
	&bcm6858_attr_fw_loaded.attr,
	&bcm6858_attr_fw_source.attr,
	&bcm6858_attr_offload_enabled.attr,
	&bcm6858_attr_fastpath_stats.attr,
	&bcm6858_attr_fp_policy.attr,
	&bcm6858_attr_poll_interval_ns.attr,
	&bcm6858_attr_core0_ctrl.attr,
	&bcm6858_attr_core0_pc.attr,
	NULL,
};

static const struct attribute_group bcm6858_xrdp_sysfs_group = {
	.attrs = bcm6858_xrdp_sysfs_attrs,
};

static int bcm6858_status_show(struct seq_file *s, void *unused)
{
	bcm6858_ports_status_show(s, unused);
	seq_puts(s, "\n");
	return bcm6858_runner_status_show(s, unused);
}
DEFINE_SHOW_ATTRIBUTE(bcm6858_status);

static void bcm6858_debug_init(struct bcm6858_xrdp_priv *priv)
{
	priv->dbg_dir = debugfs_create_dir("xrdp", NULL);
	if (!IS_ERR_OR_NULL(priv->dbg_dir)) {
		debugfs_create_file("status", 0444, priv->dbg_dir, priv,
				    &bcm6858_status_fops);
		debugfs_create_file("sbpm_status", 0444, priv->dbg_dir, priv,
				    &bcm6858_sbpm_status_fops);
		debugfs_create_file("ports_status", 0444, priv->dbg_dir, priv,
				    &bcm6858_ports_status_fops);
		debugfs_create_file("led_debug", 0444, priv->dbg_dir, priv,
				    &bcm6858_led_debug_fops);
		debugfs_create_file("runner_status", 0444, priv->dbg_dir, priv,
				    &bcm6858_runner_status_fops);
		debugfs_create_file("rx_debug", 0444, priv->dbg_dir, priv,
				    &bcm6858_rx_debug_fops);
	}

	priv->rnr_kobj = kobject_create_and_add("bcm6856_xrdp", kernel_kobj);
	if (priv->rnr_kobj) {
		if (sysfs_create_group(priv->rnr_kobj,
				       &bcm6858_xrdp_sysfs_group)) {
			kobject_put(priv->rnr_kobj);
			priv->rnr_kobj = NULL;
		}
	}
}

static void bcm6858_debug_remove(struct bcm6858_xrdp_priv *priv)
{
	if (priv->rnr_kobj) {
		sysfs_remove_group(priv->rnr_kobj, &bcm6858_xrdp_sysfs_group);
		kobject_put(priv->rnr_kobj);
		priv->rnr_kobj = NULL;
	}
	debugfs_remove_recursive(priv->dbg_dir);
	priv->dbg_dir = NULL;
}

static int bcm6858_xrdp_probe(struct platform_device *pdev)
{
	struct bcm6858_xrdp_priv *priv;
	struct device_node *mdio_np, *ports_np;
	u32 core0_ctrl;
	int ret;

	/*
	 * Defer cleanly BEFORE touching PMC/LPORT/XRDP hardware if NVMEM
	 * fixed-layout MAC cells from ubi_factory are not yet bound.
	 * Gate with driver_deferred_probe_check_state() so booting recovery
	 * initramfs on stock/blank NAND (without a factory UBI volume) never
	 * strands Ethernet permanently deferred.
	 */
	ports_np = of_get_child_by_name(pdev->dev.of_node, "ports");
	if (ports_np) {
		struct device_node *child;
		u8 mac_probe[ETH_ALEN];
		bool defer = false;

		for_each_available_child_of_node(ports_np, child) {
			if (of_get_mac_address(child, mac_probe) == -EPROBE_DEFER) {
				of_node_put(child);
				defer = true;
				break;
			}
		}
		of_node_put(ports_np);
		if (defer) {
			if (driver_deferred_probe_check_state(&pdev->dev) ==
			    -EPROBE_DEFER)
				return -EPROBE_DEFER;
			dev_info(&pdev->dev,
				 "NVMEM factory MAC unavailable after deferred probe timeout; using fallback MACs\n");
		}
	}

	priv = devm_kzalloc(&pdev->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = &pdev->dev;
	priv->pdev = pdev;
	priv->fp_policy_flags = BCM6858_FP_POLICY_DEFAULT;
	priv->pon_omci_flow = 0xffU;
	spin_lock_init(&priv->hw_lock);
	spin_lock_init(&priv->tx_lock);
	spin_lock_init(&priv->ier_lock);
	spin_lock_init(&priv->lport_lock);
	spin_lock_init(&priv->dpi_lock);
	spin_lock_init(&priv->fdb_lock);
	spin_lock_init(&priv->fp10g_lock);
	spin_lock_init(&priv->nf_lock);
	spin_lock_init(&priv->tap_lock);
	mutex_init(&priv->state_lock);
	platform_set_drvdata(pdev, priv);

	/* Power up LPORT & XRDP via PMC v2 DQM + UBUS4 credits/routes */
	bcm6858_wdt_gpio_kick();
	ret = bcm6858_pmc_lport_init();
	if (ret)
		dev_warn(&pdev->dev, "PMC LPORT init returned %d\n", ret);
	ret = bcm6858_pmc_xrdp_init();
	if (ret)
		dev_warn(&pdev->dev, "PMC XRDP init returned %d\n", ret);
	bcm6858_wdt_gpio_kick();

	/* Map hardware MMIO windows */
	priv->lport = bcm6858_map_named_or_phys(pdev, "lport",
						BCM6858_PHYS_LPORT,
						BCM6858_SIZE_LPORT, false);
	priv->wan_bbh = bcm6858_map_named_or_phys(pdev, "wan-bbh",
						  BCM6858_PHYS_WAN_BBH,
						  BCM6858_SIZE_WAN_BBH, false);
	priv->rnr_mem0 = bcm6858_map_named_or_phys(pdev, "rnr-mem0",
						   BCM6858_PHYS_RNR_MEM0,
						   BCM6858_SIZE_RNR_MEM0, false);
	priv->rnr_regs0 = bcm6858_map_named_or_phys(pdev, "rnr-regs0",
						    BCM6858_PHYS_RNR_REGS0,
						    BCM6858_SIZE_RNR_REGS0, false);
	priv->psram = bcm6858_map_named_or_phys(pdev, "psram",
						BCM6858_PHYS_PSRAM,
						BCM6858_SIZE_PSRAM, true);
	priv->fpm = bcm6858_map_named_or_phys(pdev, "fpm",
					      BCM6858_PHYS_FPM,
					      BCM6858_SIZE_FPM, false);
	priv->xrdp = bcm6858_map_named_or_phys(pdev, "xrdp",
					       BCM6858_PHYS_XRDP_PERIPH,
					       BCM6858_SIZE_XRDP_PERIPH, false);
	priv->gpio = bcm6858_map_named_or_phys(pdev, "gpio",
					       BCM6858_PHYS_GPIO,
					       BCM6858_SIZE_GPIO, false);
	priv->led_ctrl = bcm6858_map_named_or_phys(pdev, "led-ctrl",
						   BCM6858_PHYS_LED_CTRL,
						   BCM6858_SIZE_LED_CTRL, false);

	if (!priv->lport || !priv->rnr_mem0 || !priv->rnr_regs0 ||
	    !priv->psram || !priv->xrdp) {
		dev_err(&pdev->dev, "failed to map required BCM6858 XRDP windows\n");
		return -ENOMEM;
	}

	/* Initialize XRDP fabric (SBPM 4092 BNs, DSPTCHR, DMA/SDMA, UBUS, XLIF, BBH) */
	bcm6858_xrdp_hw_init(priv);
	bcm6858_fpm_init(priv);

	/* Initialize LPORT (LPORT_CTRL=0x210, 8-step QEGPHY, XLMAC defaults) */
	bcm6858_lport_init(priv);

	/* Register LPORT_MDIO Clause 22/45 bus */
	mdio_np = of_get_child_by_name(pdev->dev.of_node, "mdio");
	ret = bcm6858_mdio_init(priv, mdio_np);
	of_node_put(mdio_np);
	if (ret)
		return ret;

	/* Configure Merlin Dual SerDes 0 Lane 1 (XFI) & GPIO 55 HIGH */
	(void)bcm6858_lport_merlin_init(priv);

	/* 4-Quad Symmetric 1:1:1 NAPI (Q0 Core 3->CPU0, Q1..Q3 Cores 7/11/15->CPU1..3) */
	priv->napi_dev = alloc_netdev_dummy(0);
	if (!priv->napi_dev) {
		ret = -ENOMEM;
		goto err_mdio;
	}
	netif_napi_add(priv->napi_dev, &priv->rx_napi, bcm6858_rx_poll);

	{
		static const char *const rss_irq_names[BCM6858_RX_RSS_QUADS] = {
			"bcm6858_xrdp-rss1",
			"bcm6858_xrdp-rss2",
			"bcm6858_xrdp-rss3",
		};
		unsigned int i;

		for (i = 0; i < BCM6858_RX_RSS_QUADS; i++) {
			struct bcm6858_rx_rss_quad *rq = &priv->rx_rss[i];
			u8 q = (u8)(i + 1U);
			void __iomem *reg_win;

			rq->priv = priv;
			rq->q_idx = q;
			rq->core_id = (u8)(3U + q * 4U); /* 7, 11, 15 */
			rq->napi_dev = alloc_netdev_dummy(0);
			if (!rq->napi_dev) {
				ret = -ENOMEM;
				goto err_rss_napi;
			}
			netif_napi_add(rq->napi_dev, &rq->napi,
				       bcm6858_rx_poll_rss);

			reg_win = devm_ioremap(&pdev->dev,
					       BCM6858_PHYS_RNR_REGS0 +
					       (unsigned long)q * BCM6858_RNR_QUAD_STRIDE +
					       0x3000UL,
					       0x10U);
			rq->wakeup_reg = reg_win ?
					 (reg_win + BCM6858_RNR_CFG_CPU_WAKEUP) :
					 NULL;
		}

		hrtimer_setup(&priv->rx_timer, bcm6858_rx_timer_cb,
			      CLOCK_MONOTONIC, HRTIMER_MODE_REL);

		priv->rx_irq = platform_get_irq_optional(pdev, 0);
		if (priv->rx_irq > 0) {
			ret = devm_request_irq(&pdev->dev, priv->rx_irq,
					       bcm6858_rx_irq_handler, 0,
					       BCM6858_DRV_NAME, priv);
			if (ret) {
				dev_warn(&pdev->dev, "failed to request RX IRQ %d (%d)\n",
					 priv->rx_irq, ret);
				priv->rx_irq = 0;
			} else if (cpu_online(0)) {
				irq_set_affinity_and_hint(priv->rx_irq, cpumask_of(0));
			}
		} else {
			priv->rx_irq = 0;
		}

		for (i = 0; i < BCM6858_RX_RSS_QUADS; i++) {
			struct bcm6858_rx_rss_quad *rq = &priv->rx_rss[i];
			u8 q = rq->q_idx;

			rq->irq = platform_get_irq_optional(pdev, q);
			if (rq->irq > 0) {
				ret = devm_request_irq(&pdev->dev, rq->irq,
						       bcm6858_rx_rss_irq_handler,
						       0, rss_irq_names[i], rq);
				if (ret) {
					dev_warn(&pdev->dev,
						 "failed to request RX RSS Q%u IRQ %d (%d)\n",
						 q, rq->irq, ret);
					rq->irq = 0;
				} else if (cpu_online(q)) {
					irq_set_affinity_and_hint(rq->irq, cpumask_of(q));
				}
			} else {
				rq->irq = 0;
			}
		}
	}

	/* Load pure-source Runner Core 0 host-bridge microcode (with built-in fallback) */
	(void)core0_ctrl;
	ret = bcm6858_load_rnr_fw_name(priv, BCM6858_RNR_FW_NAME, false);
	if (ret)
		dev_warn(&pdev->dev, "Runner Core 0 microcode load failed (%d)\n",
			 ret);

	/* Optional base MAC from DT / NVMEM */
	if (!of_get_mac_address(pdev->dev.of_node, priv->base_mac) &&
	    is_valid_ether_addr(priv->base_mac))
		priv->has_base_mac = true;

	/* Publish global backend handle & register with bcm685xx_xrdp_core */
	mutex_lock(&bcm6858_offload_lock);
	g_bcm6858_priv = priv;
	mutex_unlock(&bcm6858_offload_lock);
	bcm685xx_xrdp_register_backend(&bcm6858_backend_ops);
	bcm6858_debug_init(priv);

	/* Register eth0..eth3 LAN ports + pon0 WAN port */
	ret = bcm6858_register_ports(priv);
	if (ret)
		goto err_ports;
	ret = bcm6858_register_pon_port(priv);
	if (ret)
		goto err_ports;

	INIT_DELAYED_WORK(&priv->link_work, bcm6858_link_work_fn);
	schedule_delayed_work(&priv->link_work, HZ);

	dev_info(&pdev->dev,
		 "BCM68580 XRDP/LPORT Ethernet driver ready (EMAC_0<->EMAC_4 BBH swap active)\n");
	return 0;

err_ports:
	WRITE_ONCE(priv->stopping, true);
	bcm6858_debug_remove(priv);
	bcm685xx_xrdp_unregister_backend(&bcm6858_backend_ops);
	mutex_lock(&bcm6858_offload_lock);
	if (g_bcm6858_priv == priv)
		g_bcm6858_priv = NULL;
	mutex_unlock(&bcm6858_offload_lock);
	bcm6858_unregister_ports(priv);
	bcm6858_ier_update(priv, 0U, BCM6858_RX_IRQ_MASK_ALL);
	if (priv->rx_irq > 0) {
		irq_set_affinity_and_hint(priv->rx_irq, NULL);
		devm_free_irq(&pdev->dev, priv->rx_irq, priv);
		priv->rx_irq = 0;
	}
err_rss_napi:
	{
		int q;

		for (q = (int)BCM6858_RX_RSS_QUADS - 1; q >= 0; q--) {
			struct bcm6858_rx_rss_quad *rq = &priv->rx_rss[q];

			if (rq->irq > 0) {
				irq_set_affinity_and_hint(rq->irq, NULL);
				devm_free_irq(&pdev->dev, rq->irq, rq);
				rq->irq = 0;
			}
			if (rq->napi_dev) {
				netif_napi_del(&rq->napi);
				free_netdev(rq->napi_dev);
				rq->napi_dev = NULL;
			}
		}
	}
	netif_napi_del(&priv->rx_napi);
	free_netdev(priv->napi_dev);
err_mdio:
	bcm6858_mdio_remove(priv);
	return ret;
}

static void bcm6858_xrdp_remove(struct platform_device *pdev)
{
	struct bcm6858_xrdp_priv *priv = platform_get_drvdata(pdev);
	unsigned long flags;
	int q;

	WRITE_ONCE(priv->stopping, true);
	WRITE_ONCE(priv->tx_core1_active, false);
	WRITE_ONCE(priv->rx_c3_active, false);
	for (q = 0; q < (int)BCM6858_RX_RSS_QUADS; q++)
		WRITE_ONCE(priv->rx_rss[q].active, false);
	spin_lock_irqsave(&priv->dpi_lock, flags);
	WRITE_ONCE(priv->dpi_c2_active, false);
	priv->dpi_c2_mem = NULL;
	priv->dpi_c2_wakeup = NULL;
	priv->dpi_c2_ddr_va = NULL;
	priv->dpi_c2_ddr_pa = 0;
	spin_unlock_irqrestore(&priv->dpi_lock, flags);
	spin_lock_irqsave(&priv->fdb_lock, flags);
	WRITE_ONCE(priv->fdb_c4_active, false);
	priv->fdb_c4_mem = NULL;
	priv->fdb_c4_wakeup = NULL;
	spin_unlock_irqrestore(&priv->fdb_lock, flags);
	spin_lock_irqsave(&priv->fp10g_lock, flags);
	WRITE_ONCE(priv->fp10g_en, false);
	priv->c10_mem = NULL;
	priv->c10_wakeup = NULL;
	spin_unlock_irqrestore(&priv->fp10g_lock, flags);
	spin_lock_irqsave(&priv->nf_lock, flags);
	WRITE_ONCE(priv->nf_c13_active, false);
	priv->nf_c13_mem = NULL;
	priv->nf_c13_wakeup = NULL;
	priv->nf_drop_cnt = 0U;
	spin_unlock_irqrestore(&priv->nf_lock, flags);
	spin_lock_irqsave(&priv->tap_lock, flags);
	WRITE_ONCE(priv->tap_c14_active, false);
	priv->tap_c14_mem = NULL;
	priv->tap_c14_wakeup = NULL;
	priv->tap_c14_cfg1 = 0U;
	spin_unlock_irqrestore(&priv->tap_lock, flags);
	bcm6858_debug_remove(priv);
	bcm685xx_xrdp_unregister_backend(&bcm6858_backend_ops);
	bcm6858_do_unregister_pon_ops();

	cancel_delayed_work_sync(&priv->link_work);

	mutex_lock(&priv->state_lock);
	priv->open_ports_mask = 0U;
	bcm6858_rx_engine_update_locked(priv);
	mutex_unlock(&priv->state_lock);

	if (priv->rx_irq > 0) {
		irq_set_affinity_and_hint(priv->rx_irq, NULL);
		devm_free_irq(&pdev->dev, priv->rx_irq, priv);
		priv->rx_irq = 0;
	}
	for (q = 0; q < (int)BCM6858_RX_RSS_QUADS; q++) {
		struct bcm6858_rx_rss_quad *rq = &priv->rx_rss[q];

		if (rq->irq > 0) {
			irq_set_affinity_and_hint(rq->irq, NULL);
			devm_free_irq(&pdev->dev, rq->irq, rq);
			rq->irq = 0;
		}
	}

	mutex_lock(&bcm6858_offload_lock);
	if (g_bcm6858_priv == priv)
		g_bcm6858_priv = NULL;
	mutex_unlock(&bcm6858_offload_lock);

	bcm6858_unregister_ports(priv);
	for (q = (int)BCM6858_RX_RSS_QUADS - 1; q >= 0; q--) {
		struct bcm6858_rx_rss_quad *rq = &priv->rx_rss[q];

		if (rq->napi_dev) {
			netif_napi_del(&rq->napi);
			free_netdev(rq->napi_dev);
			rq->napi_dev = NULL;
		}
	}
	if (priv->napi_dev) {
		netif_napi_del(&priv->rx_napi);
		free_netdev(priv->napi_dev);
	}
	bcm6858_mdio_remove(priv);
}

static const struct of_device_id bcm6858_xrdp_of_match[] = {
	{ .compatible = "brcm,bcm6858-xrdp-enet" },
	{ .compatible = "brcm,bcm6858-xrdp" },
	{ .compatible = "sony,nsd-g3000t-xrdp" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, bcm6858_xrdp_of_match);

static struct platform_driver bcm6858_xrdp_driver = {
	.probe	= bcm6858_xrdp_probe,
	.remove	= bcm6858_xrdp_remove,
	.driver	= {
		.name			= BCM6858_DRV_NAME,
		.of_match_table		= bcm6858_xrdp_of_match,
		.suppress_bind_attrs	= true,
	},
};
module_platform_driver(bcm6858_xrdp_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Broadcom BCM685xx OpenWrt Contributors");
MODULE_DESCRIPTION("Broadcom BCM68580 B0 XRDP / LPORT / BCM84891L Ethernet Driver");
MODULE_VERSION(BCM6858_DRV_VERSION);
MODULE_FIRMWARE(BCM6858_RNR_FW_NAME);
MODULE_FIRMWARE(BCM6858_RNR_FW_FASTPATH);
MODULE_FIRMWARE(BCM6858_BCM84891L_FW_NAME);
MODULE_FIRMWARE(BCM6858_MERLIN_FW_NAME);
