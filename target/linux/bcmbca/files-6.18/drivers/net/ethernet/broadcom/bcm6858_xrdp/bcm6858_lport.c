// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Broadcom BCM68580 Rev B0 LPORT (0x80138000): QEGPHY, 64-bit XLMAC, MAB,
 * XLIF coupling, Merlin Dual SerDes 0 Lane 1 (XFI), and 64-bit LPORT MIB.
 *
 * Pure open-source GPL-2.0-or-later implementation (ZERO proprietary blobs).
 */

#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/firmware.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/phy.h>
#include <linux/unaligned.h>

#include "bcm6858_xrdp.h"

/* ------------------------------------------------------------------
 * 64-bit indirect XLMAC & LPORT_MIB helpers (serialized by lport_lock)
 * ------------------------------------------------------------------ */

static void __iomem *bcm6858_xlmac_base(struct bcm6858_xrdp_priv *priv, u32 p)
{
	if (p < 4U)
		return priv->lport + BCM6858_LPORT_XLMAC_Q0 + p * 0x400U;
	return priv->lport + BCM6858_LPORT_XLMAC_Q1 + (p - 4U) * 0x400U;
}

static void __iomem *bcm6858_xlmac_conf(struct bcm6858_xrdp_priv *priv, u32 p)
{
	return priv->lport + ((p < 4U) ? BCM6858_LPORT_XLMAC_CONF_Q0 :
					 BCM6858_LPORT_XLMAC_CONF_Q1);
}

static void __iomem *bcm6858_mib_base(struct bcm6858_xrdp_priv *priv, u32 p)
{
	if (p < 4U)
		return priv->lport + BCM6858_LPORT_MIB_Q0 + p * 0x400U;
	return priv->lport + BCM6858_LPORT_MIB_Q1 + (p - 4U) * 0x400U;
}

static void __iomem *bcm6858_mib_conf(struct bcm6858_xrdp_priv *priv, u32 p)
{
	return priv->lport + ((p < 4U) ? BCM6858_LPORT_MIB_CONF_Q0 :
					 BCM6858_LPORT_MIB_CONF_Q1);
}

static void __iomem *bcm6858_mab_base(struct bcm6858_xrdp_priv *priv, u32 p)
{
	return priv->lport + ((p < 4U) ? BCM6858_LPORT_MAB_Q0 :
					 BCM6858_LPORT_MAB_Q1);
}

static u64 bcm6858_xlmac_read64_locked(struct bcm6858_xrdp_priv *priv,
				       u32 p, u32 off)
{
	u32 lo, hi;

	/* Reading lo32 latches hi32 into XLMAC_CONF + 0x04 (DIR_ACC_DATA_READ) */
	lo = readl_relaxed(bcm6858_xlmac_base(priv, p) + off);
	hi = readl_relaxed(bcm6858_xlmac_conf(priv, p) +
			   BCM6858_XLMAC_CONF_DIR_RD_HI);
	return ((u64)hi << 32) | lo;
}

static void bcm6858_xlmac_write64_locked(struct bcm6858_xrdp_priv *priv,
					 u32 p, u32 off, u64 val)
{
	/* Writing hi32 first, then lo32 commits the atomic 64-bit XLMAC write */
	writel_relaxed(upper_32_bits(val),
		       bcm6858_xlmac_conf(priv, p) + BCM6858_XLMAC_CONF_DIR_WR_HI);
	writel_relaxed(lower_32_bits(val), bcm6858_xlmac_base(priv, p) + off);
	wmb();
}

static u64 bcm6858_xlmac_read64(struct bcm6858_xrdp_priv *priv, u32 p, u32 off)
{
	unsigned long flags;
	u64 v;

	spin_lock_irqsave(&priv->lport_lock, flags);
	v = bcm6858_xlmac_read64_locked(priv, p, off);
	spin_unlock_irqrestore(&priv->lport_lock, flags);
	return v;
}

static void bcm6858_xlmac_write64(struct bcm6858_xrdp_priv *priv,
				  u32 p, u32 off, u64 val)
{
	unsigned long flags;

	spin_lock_irqsave(&priv->lport_lock, flags);
	bcm6858_xlmac_write64_locked(priv, p, off, val);
	spin_unlock_irqrestore(&priv->lport_lock, flags);
}

static u64 bcm6858_mib_read64_locked(struct bcm6858_xrdp_priv *priv,
				     u32 p, u32 off, u64 mask)
{
	u32 lo, hi;

	lo = readl_relaxed(bcm6858_mib_base(priv, p) + off);
	hi = readl_relaxed(bcm6858_mib_conf(priv, p) + BCM6858_MIB_CONF_RD_HI);
	return (((u64)hi << 32) | lo) & mask;
}

void bcm6858_lport_read_mib(struct bcm6858_xrdp_priv *priv, u32 lport,
			    struct bcm6858_mib_shadow *out)
{
	unsigned long flags;

	if (!priv->lport || lport >= BCM6858_MAX_LPORT_PORTS || !out)
		return;

	spin_lock_irqsave(&priv->lport_lock, flags);
	out->rx_packets = bcm6858_mib_read64_locked(priv, lport, BCM6858_MIB_GRXPKT,
						    BCM6858_MIB_PKT_MASK);
	out->rx_bytes = bcm6858_mib_read64_locked(priv, lport, BCM6858_MIB_GRXBYT,
						  BCM6858_MIB_BYT_MASK);
	out->rx_multicast = bcm6858_mib_read64_locked(priv, lport, BCM6858_MIB_GRXMCA,
						      BCM6858_MIB_PKT_MASK);
	out->rx_broadcast = bcm6858_mib_read64_locked(priv, lport, BCM6858_MIB_GRXBCA,
						      BCM6858_MIB_PKT_MASK);
	out->rx_unicast = bcm6858_mib_read64_locked(priv, lport, BCM6858_MIB_GRXUCA,
						    BCM6858_MIB_PKT_MASK);
	out->rx_fcs_errors = bcm6858_mib_read64_locked(priv, lport, BCM6858_MIB_GRXFCS,
						       BCM6858_MIB_PKT_MASK);
	out->rx_align_errors = bcm6858_mib_read64_locked(priv, lport, BCM6858_MIB_GRXALN,
							 BCM6858_MIB_PKT_MASK);
	out->rx_overrun = bcm6858_mib_read64_locked(priv, lport, BCM6858_MIB_GRXOVR,
						    BCM6858_MIB_PKT_MASK);
	out->rx_jabber = bcm6858_mib_read64_locked(priv, lport, BCM6858_MIB_GRXJBR,
						   BCM6858_MIB_PKT_MASK);
	out->rx_mtu_errors = bcm6858_mib_read64_locked(priv, lport, BCM6858_MIB_GRXMTUE,
						       BCM6858_MIB_PKT_MASK);

	out->tx_packets = bcm6858_mib_read64_locked(priv, lport, BCM6858_MIB_GTXPKT,
						    BCM6858_MIB_PKT_MASK);
	out->tx_bytes = bcm6858_mib_read64_locked(priv, lport, BCM6858_MIB_GTXBYT,
						  BCM6858_MIB_BYT_MASK);
	out->tx_multicast = bcm6858_mib_read64_locked(priv, lport, BCM6858_MIB_GTXMCA,
						      BCM6858_MIB_PKT_MASK);
	out->tx_broadcast = bcm6858_mib_read64_locked(priv, lport, BCM6858_MIB_GTXBCA,
						      BCM6858_MIB_PKT_MASK);
	out->tx_unicast = bcm6858_mib_read64_locked(priv, lport, BCM6858_MIB_GTXUCA,
						    BCM6858_MIB_PKT_MASK);
	out->tx_fcs_errors = bcm6858_mib_read64_locked(priv, lport, BCM6858_MIB_GTXFCS,
						       BCM6858_MIB_PKT_MASK);
	out->tx_overrun = bcm6858_mib_read64_locked(priv, lport, BCM6858_MIB_GTXOVR,
						    BCM6858_MIB_PKT_MASK);
	out->tx_jabber = bcm6858_mib_read64_locked(priv, lport, BCM6858_MIB_GTXJBR,
						   BCM6858_MIB_PKT_MASK);
	spin_unlock_irqrestore(&priv->lport_lock, flags);
}

u32 bcm6858_lport_read_tx_pkts(struct bcm6858_xrdp_priv *priv, u32 lport)
{
	unsigned long flags;
	u64 val;

	if (!priv->lport || lport >= BCM6858_MAX_LPORT_PORTS)
		return 0;

	spin_lock_irqsave(&priv->lport_lock, flags);
	val = bcm6858_mib_read64_locked(priv, lport, BCM6858_MIB_GTXPKT,
					BCM6858_MIB_PKT_MASK);
	spin_unlock_irqrestore(&priv->lport_lock, flags);
	return (u32)val;
}

/* ------------------------------------------------------------------
 * LPORT_MAB + XLMAC_CTRL.SOFT_RESET + XLIF[p]+0x48 BIT(12) coupling
 * ------------------------------------------------------------------ */

static void bcm6858_mab_port_reset(struct bcm6858_xrdp_priv *priv,
				   u32 lport, bool assert_rst)
{
	void __iomem *mab = bcm6858_mab_base(priv, lport);
	unsigned long flags;
	u32 mask, v;

	if (lport == 4U)
		mask = BCM6858_MAB_XGMII_TX_RST | BCM6858_MAB_XGMII_RX_RST;
	else
		mask = BCM6858_MAB_GMII_TX_RST(lport) |
		       BCM6858_MAB_GMII_RX_RST(lport);

	spin_lock_irqsave(&priv->lport_lock, flags);
	v = readl_relaxed(mab + BCM6858_MAB_CNTRL);
	if (assert_rst)
		v |= mask;
	else
		v &= ~mask;
	writel_relaxed(v, mab + BCM6858_MAB_CNTRL);
	wmb();
	spin_unlock_irqrestore(&priv->lport_lock, flags);
}

void bcm6858_lport_port_enable(struct bcm6858_xrdp_priv *priv,
			       u32 lport, bool enable)
{
	void __iomem *xlif;
	u64 ctrl;
	u32 cred;

	if (!priv->lport || !priv->xrdp || lport >= BCM6858_MAX_LPORT_PORTS)
		return;

	xlif = priv->xrdp + BCM6858_XRDP_XLIF(lport);

	if (!enable) {
		/* Mandatory Disable Order: MAB rst -> XLMAC SOFT_RESET -> XLIF+0x48 BIT(12) */
		bcm6858_mab_port_reset(priv, lport, true);

		ctrl = bcm6858_xlmac_read64(priv, lport, BCM6858_XLMAC_CTRL);
		ctrl &= ~(BCM6858_XLMAC_CTRL_TX_EN | BCM6858_XLMAC_CTRL_RX_EN |
			  BCM6858_XLMAC_CTRL_SW_LINK);
		ctrl |= BCM6858_XLMAC_CTRL_SOFT_RESET;
		bcm6858_xlmac_write64(priv, lport, BCM6858_XLMAC_CTRL, ctrl);
		udelay(1000);

		cred = readl_relaxed(xlif + BCM6858_XLIF_SET_CREDITS);
		writel_relaxed(cred | BCM6858_XLIF_SET_CREDITS_FLUSH,
			       xlif + BCM6858_XLIF_SET_CREDITS);
		wmb();
		udelay(1000);
	} else {
		/* Mandatory Enable Order: clear XLIF BIT(12) -> clear SOFT_RESET -> deassert MAB */
		cred = readl_relaxed(xlif + BCM6858_XLIF_SET_CREDITS);
		writel_relaxed(cred & ~BCM6858_XLIF_SET_CREDITS_FLUSH,
			       xlif + BCM6858_XLIF_SET_CREDITS);
		wmb();
		udelay(1000);

		ctrl = bcm6858_xlmac_read64(priv, lport, BCM6858_XLMAC_CTRL);
		ctrl &= ~BCM6858_XLMAC_CTRL_SOFT_RESET;
		ctrl |= BCM6858_XLMAC_CTRL_TX_EN | BCM6858_XLMAC_CTRL_RX_EN |
			BCM6858_XLMAC_CTRL_SW_LINK | BCM6858_XLMAC_CTRL_LINK_SEL;
		bcm6858_xlmac_write64(priv, lport, BCM6858_XLMAC_CTRL, ctrl);
		udelay(1000);

		bcm6858_mab_port_reset(priv, lport, false);
		udelay(1000);
	}
}

void bcm6858_lport_port_set_speed(struct bcm6858_xrdp_priv *priv,
				  u32 lport, int speed, int duplex)
{
	u64 mode, tx_ctrl;
	u64 spd_code;
	bool throttle_5g = false;

	if (!priv->lport || lport >= BCM6858_MAX_LPORT_PORTS)
		return;

	switch (speed) {
	case SPEED_10:
		spd_code = BCM6858_XLMAC_SPEED_10M;
		break;
	case SPEED_100:
		spd_code = BCM6858_XLMAC_SPEED_100M;
		break;
	case SPEED_2500:
		spd_code = BCM6858_XLMAC_SPEED_2P5G;
		break;
	case SPEED_5000:
		/* Verified from port_lport_cfg_set: 5G = 10G mode + 0x3f/0x3f TX throttle */
		spd_code = BCM6858_XLMAC_SPEED_10G;
		throttle_5g = true;
		break;
	case SPEED_10000:
		spd_code = BCM6858_XLMAC_SPEED_10G;
		break;
	case SPEED_1000:
	default:
		spd_code = BCM6858_XLMAC_SPEED_1G;
		break;
	}

	mode = bcm6858_xlmac_read64(priv, lport, BCM6858_XLMAC_MODE);
	mode &= ~(BCM6858_XLMAC_MODE_SPEED_MASK | 0x0fULL);
	mode |= spd_code << BCM6858_XLMAC_MODE_SPEED_SH;
	bcm6858_xlmac_write64(priv, lport, BCM6858_XLMAC_MODE, mode);

	/*
	 * Verified from stock lport_init_driver / ag_drv_lport_xlmac_tx_ctrl_set:
	 *   [1:0]   CRC_MODE = 0 (APPEND)
	 *   [2]     DISCARD = 0 (MUST be 0; BIT 2=1 silently drops 100% TX!)
	 *   [4]     PAD_EN = 1
	 *   [11:5]  PAD_THRESHOLD = 64
	 *   [18:12] AVERAGE_IPG = 12
	 *   [36:33] TX_PREAMBLE_LENGTH = 8
	 *   [41:38] TX_THRESHOLD = 4
	 */
	tx_ctrl = bcm6858_xlmac_read64(priv, lport, BCM6858_XLMAC_TX_CTRL);
	tx_ctrl &= ~(BCM6858_XLMAC_TX_CRC_MODE_MSK |
		     BCM6858_XLMAC_TX_DISCARD |
		     BCM6858_XLMAC_TX_PAD_TH_MSK |
		     BCM6858_XLMAC_TX_AVG_IPG_MSK |
		     BCM6858_XLMAC_TX_THROT_NUM_MSK |
		     BCM6858_XLMAC_TX_THROT_DEN_MSK |
		     BCM6858_XLMAC_TX_PREAMBLE_MSK |
		     BCM6858_XLMAC_TX_THRESH_MSK);
	tx_ctrl |= BCM6858_XLMAC_TX_PAD_EN |
		   (64ULL << BCM6858_XLMAC_TX_PAD_TH_SH) |
		   (12ULL << BCM6858_XLMAC_TX_AVG_IPG_SH) |
		   (8ULL << BCM6858_XLMAC_TX_PREAMBLE_SH) |
		   (4ULL << BCM6858_XLMAC_TX_THRESH_SH);
	if (throttle_5g) {
		tx_ctrl |= (0x3fULL << BCM6858_XLMAC_TX_THROT_NUM_SH) |
			   (0x3fULL << BCM6858_XLMAC_TX_THROT_DEN_SH);
	}
	bcm6858_xlmac_write64(priv, lport, BCM6858_XLMAC_TX_CTRL, tx_ctrl);
}

void bcm6858_lport_port_set_mtu(struct bcm6858_xrdp_priv *priv,
				u32 lport, u32 max_frame)
{
	if (!priv->lport || lport >= BCM6858_MAX_LPORT_PORTS)
		return;

	bcm6858_xlmac_write64(priv, lport, BCM6858_XLMAC_RX_MAX_SIZE,
			      (u64)clamp_t(u32, max_frame, 1518U, 9216U));
}

/* ------------------------------------------------------------------
 * 8-Step Internal QEGPHY Bring-Up (LPORT_CTRL @ 0x8013c040..0x48)
 * ------------------------------------------------------------------ */

static int bcm6858_qegphy_init(struct bcm6858_xrdp_priv *priv)
{
	void __iomem *ctrl = priv->lport + BCM6858_LPORT_CTRL;
	u32 qctrl, qtest, qstat;
	int ret;

	/* Step 1: Read current QEGPHY_CNTRL & QEGPHY_TEST_CNTRL */
	qctrl = readl_relaxed(ctrl + BCM6858_QEGPHY_CNTRL);
	qtest = readl_relaxed(ctrl + BCM6858_QEGPHY_TEST_CNTRL);

	/* Step 2: Assert PHY_RESET (bit 8) */
	qctrl |= BCM6858_QEGPHY_CNTRL_RESET;
	writel_relaxed(qctrl, ctrl + BCM6858_QEGPHY_CNTRL);
	usleep_range(900, 1200);

	/* Step 3: Set QEGPHY_TEST_CNTRL bit 1 */
	qtest |= BIT(1);
	writel_relaxed(qtest, ctrl + BCM6858_QEGPHY_TEST_CNTRL);
	usleep_range(900, 1200);

	/* Step 4: Clear IDDQ_BIAS (bit 6) and IDDQ_GLOBAL_PWR (bit 0) */
	qctrl &= ~(BCM6858_QEGPHY_CNTRL_IDDQ_BIAS |
		   BCM6858_QEGPHY_CNTRL_IDDQ_GLBL);
	writel_relaxed(qctrl, ctrl + BCM6858_QEGPHY_CNTRL);
	usleep_range(900, 1200);

	/* Step 5: Set PHYAD = 1 ([16:12]) & EXT_PWR_DOWN = 0x8 ([4:1], port 3 off) */
	qctrl &= ~(BCM6858_QEGPHY_CNTRL_PHYAD_MSK |
		   BCM6858_QEGPHY_CNTRL_EXT_PD_MSK);
	qctrl |= (1U << BCM6858_QEGPHY_CNTRL_PHYAD_SH) |
		 (0x8U << BCM6858_QEGPHY_CNTRL_EXT_PD_SH);
	writel_relaxed(qctrl, ctrl + BCM6858_QEGPHY_CNTRL);
	usleep_range(900, 1200);

	/* Step 6: Clear QEGPHY_TEST_CNTRL bit 1 */
	qtest &= ~BIT(1);
	writel_relaxed(qtest, ctrl + BCM6858_QEGPHY_TEST_CNTRL);
	usleep_range(900, 1200);

	/* Step 7: Deassert PHY_RESET (bit 8) */
	qctrl &= ~BCM6858_QEGPHY_CNTRL_RESET;
	writel_relaxed(qctrl, ctrl + BCM6858_QEGPHY_CNTRL);
	usleep_range(900, 1200);

	/* Step 8: Poll QEGPHY_STATUS BIT(8) PLL_LOCK */
	ret = readl_poll_timeout(ctrl + BCM6858_QEGPHY_STATUS, qstat,
				 (qstat & BCM6858_QEGPHY_STAT_PLL_LOCK),
				 100, 50000);
	if (ret)
		dev_warn(priv->dev, "QEGPHY PLL_LOCK timeout (status=0x%08x)\n",
			 qstat);
	else
		dev_info(priv->dev,
			 "QEGPHY PLL locked (PHYAD=1..3, EXT_PWR_DOWN=0x8, status=0x%08x)\n",
			 qstat);
	return ret;
}

/* ------------------------------------------------------------------
 * Merlin 10G Dual SerDes 0 Lane 1 (LPORT_SRDS @ 0x8013c00c, inverted mask!)
 * ------------------------------------------------------------------ */

static int bcm6858_srds0_write(struct bcm6858_xrdp_priv *priv, u32 reg_addr,
			       u16 mask, u16 val)
{
	void __iomem *srds = priv->lport + BCM6858_LPORT_SRDS;
	u32 v;
	int ret;

	writel_relaxed(reg_addr, srds + BCM6858_SRDS0_ADDR);
	/* Hardware trap: LPORT_SRDS INDIR_ACC_MASK is INVERTED (0=modify, 1=preserve)! */
	writel_relaxed((u32)(u16)(~mask), srds + BCM6858_SRDS0_MASK);
	writel_relaxed(BCM6858_SRDS_CMD_START_BUSY | (val & BCM6858_SRDS_DATA_MASK),
		       srds + BCM6858_SRDS0_CNTRL);
	wmb();
	udelay(10);

	ret = readl_poll_timeout_atomic(srds + BCM6858_SRDS0_CNTRL, v,
					!(v & BCM6858_SRDS_CMD_START_BUSY),
					5, 5000);
	if (ret)
		return ret;
	if (v & BCM6858_SRDS_CMD_ERR)
		return -EIO;
	return 0;
}

static int bcm6858_srds0_read(struct bcm6858_xrdp_priv *priv, u32 reg_addr,
			      u16 mask, u16 *val_out)
{
	void __iomem *srds = priv->lport + BCM6858_LPORT_SRDS;
	u32 v;
	int ret;

	writel_relaxed(reg_addr, srds + BCM6858_SRDS0_ADDR);
	writel_relaxed(0U, srds + BCM6858_SRDS0_MASK);
	writel_relaxed(BCM6858_SRDS_CMD_START_BUSY | BCM6858_SRDS_CMD_READ,
		       srds + BCM6858_SRDS0_CNTRL);
	wmb();
	udelay(10);

	ret = readl_poll_timeout_atomic(srds + BCM6858_SRDS0_CNTRL, v,
					!(v & BCM6858_SRDS_CMD_START_BUSY),
					5, 5000);
	if (ret)
		return ret;
	if (v & BCM6858_SRDS_CMD_ERR)
		return -EIO;
	*val_out = (u16)(v & BCM6858_SRDS_DATA_MASK) & mask;
	return 0;
}

/*
 * Stock vmlinux-2024.elf lport_serdes_init (0xffffffc0003fabd4..0x3fac48) +
 * merlin_direct_core_init (0xffffffc000411668..0x411930):
 *  1. Release DUAL_SERDES_0_CNTRL (0x8013c04c) resets & IDDQ, set prtad=8.
 *  2. Initialize Merlin PMD PRAM, stream uCode (accepting odd sizes such as
 *     stock 25,503 B = 0x639f with zero-padded trailing byte), verify status,
 *     activate uC, and configure core PLL defaults.
 */
static int bcm6858_merlin_load_ucode(struct bcm6858_xrdp_priv *priv)
{
	void __iomem *srds = priv->lport + BCM6858_LPORT_SRDS;
	const struct firmware *fw = NULL;
	u16 sts = 0, err0 = 0, err1 = 0;
	u32 dctrl;
	size_t i;
	int ret;

	ret = request_firmware_direct(&fw, BCM6858_MERLIN_FW_NAME, priv->dev);
	if (ret) {
		dev_info(priv->dev,
			 "Merlin SerDes firmware '%s' unavailable (%d); continuing without uCode (eth0..eth2 unaffected)\n",
			 BCM6858_MERLIN_FW_NAME, ret);
		return ret;
	}

	if (!fw->size || fw->size > 0xffffU) {
		dev_err(priv->dev, "Merlin firmware invalid size %zu\n", fw->size);
		release_firmware(fw);
		return -EINVAL;
	}

	dev_info(priv->dev, "uploading Merlin SerDes firmware '%s' (%zu bytes)...\n",
		 BCM6858_MERLIN_FW_NAME, fw->size);

	/* Step 1: DUAL_SERDES_0_CNTRL reset/IDDQ release + prtad=8 */
	dctrl = readl_relaxed(srds + BCM6858_SRDS0_DUAL_CNTRL);
	dctrl |= BIT(2) | BIT(1); /* assert serdes_reset & refclk_reset */
	writel_relaxed(dctrl, srds + BCM6858_SRDS0_DUAL_CNTRL);
	wmb();
	usleep_range(1000, 1500);

	dctrl &= ~BIT(0); /* clear IDDQ */
	writel_relaxed(dctrl, srds + BCM6858_SRDS0_DUAL_CNTRL);
	wmb();
	usleep_range(1000, 1500);

	dctrl &= ~(BIT(2) | BIT(1)); /* deassert serdes_reset & refclk_reset */
	writel_relaxed(dctrl, srds + BCM6858_SRDS0_DUAL_CNTRL);
	wmb();
	usleep_range(1000, 1500);

	dctrl = (dctrl & ~(0x1fU << 8)) | (0x8U << 8); /* serdes_prtad = 8 */
	writel_relaxed(dctrl, srds + BCM6858_SRDS0_DUAL_CNTRL);
	wmb();
	usleep_range(1000, 1500);

	/* Step 2: Merlin PMD core reset & PRAM init (stock merlin_direct_core_init) */
	ret = bcm6858_srds0_write(priv, 0x0800d0f2U, 0x0040U, 0x0040U);
	ret |= bcm6858_srds0_write(priv, 0x0800d0f2U, 0x0001U, 0x0001U);
	ret |= bcm6858_srds0_write(priv, 0x0800d20dU, 0x0002U, 0x0002U);
	ret |= bcm6858_srds0_write(priv, 0x0800d20dU, 0x0001U, 0x0001U);
	ret |= bcm6858_srds0_write(priv, 0x0800d202U, 0x8000U, 0x8000U);
	if (ret)
		goto out_rel;

	usleep_range(1000, 1500);
	ret = bcm6858_srds0_read(priv, 0x0800d205U, 0x8000U, &sts);
	if (ret || !(sts & 0x8000U)) {
		dev_warn(priv->dev, "Merlin PRAM init not ready (ret=%d sts=0x%04x)\n",
			 ret, sts);
		ret = ret ? ret : -EIO;
		goto out_rel;
	}

	/* Step 3: Program size, base=0, enable auto-inc + PRAM write, stream uCode */
	ret = bcm6858_srds0_write(priv, 0x0800d200U, 0xffffU, (u16)fw->size);
	ret |= bcm6858_srds0_write(priv, 0x0800d201U, 0xffffU, 0x0000U);
	ret |= bcm6858_srds0_write(priv, 0x0800d202U, 0x0002U, 0x0000U);
	ret |= bcm6858_srds0_write(priv, 0x0800d202U, 0x0008U, 0x0008U);
	ret |= bcm6858_srds0_write(priv, 0x0800d202U, 0x0001U, 0x0001U);
	if (ret)
		goto out_rel;

	for (i = 0; i < fw->size; i += 2U) {
		u16 word = fw->data[i];

		if (i + 1U < fw->size)
			word |= (u16)fw->data[i + 1U] << 8;
		ret = bcm6858_srds0_write(priv, 0x0800d203U, 0xffffU, word);
		if (ret)
			goto out_rel;
	}

	/* Step 4: Finalize PRAM load, check error flags, activate uC & core PLL */
	ret = bcm6858_srds0_write(priv, 0x0800d202U, 0x0008U, 0x0000U);
	ret |= bcm6858_srds0_write(priv, 0x0800d202U, 0x0001U, 0x0000U);
	ret |= bcm6858_srds0_write(priv, 0x0800d202U, 0x0002U, 0x0002U);
	ret |= bcm6858_srds0_read(priv, 0x0800d205U, 0x0001U, &err0);
	ret |= bcm6858_srds0_read(priv, 0x0800d205U, 0x0002U, &err1);
	if (ret || err0 || err1) {
		dev_warn(priv->dev, "Merlin PRAM verify failed (ret=%d err0=0x%x err1=0x%x)\n",
			 ret, err0, err1);
		ret = ret ? ret : -EIO;
		goto out_rel;
	}

	ret = bcm6858_srds0_write(priv, 0x0800d202U, 0x0010U, 0x0010U);
	usleep_range(1000, 1500);
	/* Step 5: Complete stock merlin_direct_core_init PLL, PCS/PMD & uC handshake */
	ret |= bcm6858_srds0_write(priv, 0x0800ffdcU, 0x001fU, 0x000aU);
	ret |= bcm6858_srds0_write(priv, 0x0800d0b9U, 0x0001U, 0x0000U);
	ret |= bcm6858_srds0_write(priv, 0x0800d0b3U, 0xf800U, 0x2000U);
	ret |= bcm6858_srds0_write(priv, 0x0800d0b6U, 0xf000U, 0x0000U);
	ret |= bcm6858_srds0_write(priv, 0x0800d0b7U, 0x3fffU, 0x1000U);
	ret |= bcm6858_srds0_write(priv, 0x0800d0b8U, 0x4000U, 0x4000U);
	ret |= bcm6858_srds0_write(priv, 0x0800d0b8U, 0x2000U, 0x2000U);
	ret |= bcm6858_srds0_write(priv, 0x0800d0b8U, 0x1000U, 0x0000U);
	ret |= bcm6858_srds0_write(priv, 0x0800d0b8U, 0x0800U, 0x0800U);
	ret |= bcm6858_srds0_write(priv, 0x0800d0b8U, 0x0400U, 0x0400U);
	ret |= bcm6858_srds0_write(priv, 0x0800d0b8U, 0x03ffU, 0x00ceU);
	ret |= bcm6858_srds0_write(priv, 0x0800d0b9U, 0x0007U, 0x0003U);
	ret |= bcm6858_srds0_write(priv, 0x18009100U, 0xe000U, 0xc000U);
	ret |= bcm6858_srds0_write(priv, 0x18009107U, 0x8000U, 0x0000U);
	ret |= bcm6858_srds0_write(priv, 0x18009250U, 0xffffU, 0x029aU);
	ret |= bcm6858_srds0_write(priv, 0x18009251U, 0xffffU, 0x029aU);
	ret |= bcm6858_srds0_write(priv, 0x18009252U, 0xffffU, 0xa000U);
	ret |= bcm6858_srds0_write(priv, 0x18009253U, 0xffffU, 0x10eeU);
	ret |= bcm6858_srds0_write(priv, 0x18009254U, 0xffffU, 0xa000U);
	ret |= bcm6858_srds0_write(priv, 0x18009255U, 0xffffU, 0x0bb8U);
	ret |= bcm6858_srds0_write(priv, 0x18009256U, 0xffffU, 0x1b00U);
	ret |= bcm6858_srds0_write(priv, 0x18009257U, 0xffffU, 0x8235U);
	ret |= bcm6858_srds0_write(priv, 0x18009258U, 0xffffU, 0x8235U);
	ret |= bcm6858_srds0_write(priv, 0x1800925aU, 0xffffU, 0x8235U);
	ret |= bcm6858_srds0_write(priv, 0x1800925cU, 0xffffU, 0x000fU);
	ret |= bcm6858_srds0_write(priv, 0x0800d0f2U, 0x0001U, 0x0001U);
	usleep_range(1000, 1500);
	ret |= bcm6858_srds0_write(priv, 0x0800d202U, 0x0180U, 0x0100U);
	ret |= bcm6858_srds0_write(priv, 0x0800d202U, 0x0200U, 0x0200U);
	ret |= bcm6858_srds0_write(priv, 0x0800d201U, 0xffffU, 0x005fU);
	ret |= bcm6858_srds0_write(priv, 0x0800d203U, 0xffffU, 0x0001U);

	if (!ret) {
		u32 ssts = 0;

		if (readl_poll_timeout(srds + BCM6858_SRDS0_DUAL_STATUS, ssts,
				       (ssts & BIT(6)), 1000, 100000))
			dev_warn(priv->dev,
				 "Merlin Dual SerDes 0 PLL_LOCK timeout (status=0x%08x)\n",
				 ssts);
		else
			dev_info(priv->dev,
				 "Merlin Dual SerDes 0 PLL locked (status=0x%08x)\n",
				 ssts);
		priv->merlin_ucode_loaded = true;
	}

out_rel:
	release_firmware(fw);
	return ret;
}

/*
 * Configure Merlin Dual SerDes 0, Lane 1 (LPORT port 4 / eth3) for 10G XFI.
 */
int bcm6858_lport_merlin_init(struct bcm6858_xrdp_priv *priv)
{
	const u32 lane_off = 1U << 16; /* Dual SerDes 0, Lane 1 */
	int ret;

	/* Ensure GPIO 55 (BCM84891L 10G PHY enable) is func 5 and driven HIGH */
	bcm6858_gpio_set_pinmux(BCM6858_GPIO_XGPHY_EN, BCM6858_PINMUX_FUNC_GPIO);
	bcm6858_gpio_set_output(BCM6858_GPIO_XGPHY_EN, true);
	msleep(20);

	/* Upload optional user-extracted Merlin microcode via request_firmware() */
	ret = bcm6858_merlin_load_ucode(priv);
	if (ret)
		return ret;

	/* Verified merlin_direct_lane_init(protocol=XFI) register sequence */
	ret = bcm6858_srds0_write(priv, 0x1800c30bU | lane_off, 0x0800U, 0x0000U);
	ret |= bcm6858_srds0_write(priv, 0x1800c30bU | lane_off, 0x0040U, 0x0040U);
	ret |= bcm6858_srds0_write(priv, 0x1800c30bU | lane_off, 0x003fU, 0x000fU);
	ret |= bcm6858_srds0_write(priv, 0x1800c457U | lane_off, 0x0001U, 0x0001U);
	ret |= bcm6858_srds0_write(priv, 0x1800c30bU | lane_off, 0x0080U, 0x0080U);
	ret |= bcm6858_srds0_write(priv, 0x1800c433U | lane_off, 0x0002U, 0x0002U);
	ret |= bcm6858_srds0_write(priv, 0x1800c433U | lane_off, 0x0001U, 0x0001U);
	ret |= bcm6858_srds0_write(priv, 0x1800c450U | lane_off, 0x0004U, 0x0004U);

	if (ret)
		dev_warn(priv->dev, "Merlin Dual SerDes 0 Lane 1 XFI init warning (%d)\n",
			 ret);
	else
		dev_info(priv->dev, "Merlin Dual SerDes 0 Lane 1 XFI configured (ucode=%u)\n",
			 priv->merlin_ucode_loaded ? 1U : 0U);
	return ret;
}

/*
 * Configure BOTH:
 *  1) SoC Parallel LED Controller (0xff800800, matching stock bcm_common_led_init,
 *     bcm_common_led_setAllSoftLedsOff, and bcm_init_pinmux -> bcm_led_set_source)
 *     so LPORT_LED hardware channels 0,1 (eth0), 3,4 (eth1), 6,7 (eth2) are
 *     routed to GPIO 62/63/65/66/68/69 (pinmux func 6) with full brightness
 *     and active-LOW output polarity.
 *  2) LPORT_LED block (0x8013c074 + p*0x0c) and LPORT_CTRL_LED_SERIAL_CNTRL
 *     (0x8013c0d8) configured for unified XG2010G-style port LED semantics:
 *     - Unplugged (NO_LINK): both left green (LED0) and right amber (LED1) OFF.
 *     - Connected (10M/100M/1000M):
 *         LED0 (left green,  GPIO 62/65/68 func 6, OPTLED 0/3/6): SOLID ON (Link)
 *         LED1 (right amber, GPIO 63/66/69 func 6, OPTLED 1/4/7): ON + BLINK on RX/TX
 *     - Active-LOW encoding (0=ON, 1=OFF):
 *         NO_LINK=7 (all OFF), 10M=4 (0b100: green+amber ON),
 *         100M=4 (0b100), 1000M=4 (0b100), 2500M=7, 10G=7 -> 0x0003f927
 *     - Activity blink select (1=LED0, 2=LED1):
 *         NO_LINK=0, 10M=2, 100M=2, 1000M=2, 2500M=0, 10G=0 -> 0x00000490
 */
static void bcm6858_lport_leds_init(struct bcm6858_xrdp_priv *priv)
{
	void __iomem *ctrl = priv->lport + BCM6858_LPORT_CTRL;
	u32 ser_before, ser, blink;
	u32 p0_cntrl_def = 0, p0_sel_def = 0, p0_enc_def = 0;
	u32 p;

	const u32 g3000t_sel = (0U << 15) | (0U << 12) | (2U << 9) |
			       (2U << 6) | (2U << 3) | 0U; /* 0x00000490 */
	const u32 g3000t_enc = (7U << 15) | (7U << 12) | (4U << 9) |
			       (4U << 6) | (4U << 3) | 7U; /* 0x0003f927 */

	if (priv->led_ctrl) {
		void __iomem *lc = priv->led_ctrl;
		u32 glb_def = readl_relaxed(lc + BCM6858_LED_GLB_CTRL);
		u32 mask_def = readl_relaxed(lc + BCM6858_LED_MASK);
		u32 hwen_def = readl_relaxed(lc + BCM6858_LED_HW_EN);
		u32 fr1_def = readl_relaxed(lc + BCM6858_LED_FLASH_RATE1);
		u32 brt_def = readl_relaxed(lc + BCM6858_LED_BRIGHT_CTRL(0));
		u32 hpol_def = readl_relaxed(lc + BCM6858_LED_HW_POLARITY);
		u32 ppol_def = readl_relaxed(lc + BCM6858_LED_PAR_POLARITY);
		u32 fbrt_def = readl_relaxed(lc + BCM6858_LED_FLASH_BRT_CTRL);

		/* Stock bcm_common_led_init() */
		writel_relaxed(0x0000000aU, lc + BCM6858_LED_GLB_CTRL);
		for (p = 0; p < 4U; p++) {
			writel_relaxed(0x00000000U,
				       lc + BCM6858_LED_FLASH_RATE(p));
			writel_relaxed(0x88888888U,
				       lc + BCM6858_LED_BRIGHT_CTRL(p));
		}
		writel_relaxed(0xc0000000U, lc + BCM6858_LED_HW_POLARITY);

		/* Stock bcm_common_led_setAllSoftLedsOff() */
		writel_relaxed(0x00000000U, lc + BCM6858_LED_SW_DATA);
		writel_relaxed(0x00000000U, lc + BCM6858_LED_SW_POLARITY);
		writel_relaxed(0x00000000U, lc + BCM6858_LED_PAR_POLARITY);
		writel_relaxed(0x00000000U, lc + BCM6858_LED_SER_POLARITY);

		/* Stock bcm_init_pinmux() + bcm_led_set_source(0, 0x000000db) */
		writel_relaxed(0x00000000U, lc + BCM6858_LED_SER_SHIFT_SEL);
		writel_relaxed(BCM6858_G3000T_HW_LED_MASK, lc + BCM6858_LED_MASK);
		writel_relaxed(BCM6858_G3000T_HW_LED_MASK, lc + BCM6858_LED_HW_EN);
		wmb();

		dev_info(priv->dev,
			 "LED_CTRL(0xff800800) init (def glb=0x%x mask=0x%x hwen=0x%x fr1=0x%08x brt=0x%08x hpol=0x%08x ppol=0x%x fbrt=0x%08x -> hwen=0x%x hw_sts=0x%08x p_out=0x%08x)\n",
			 glb_def, mask_def, hwen_def, fr1_def, brt_def,
			 hpol_def, ppol_def, fbrt_def,
			 BCM6858_G3000T_HW_LED_MASK,
			 readl_relaxed(lc + BCM6858_LED_HW_STATUS),
			 readl_relaxed(lc + BCM6858_LED_P_OUT_STATUS));
	}

	blink = readl_relaxed(ctrl + BCM6858_LPORT_CTRL_LED_BLINK);
	ser_before = readl_relaxed(ctrl + BCM6858_LPORT_CTRL_LED_SERIAL);

	for (p = 0; p < 3U; p++) {
		void __iomem *led = priv->lport + BCM6858_LPORT_LED_BASE +
				    p * BCM6858_LPORT_LED_STRIDE;
		u32 cntrl, sel, enc;

		cntrl = readl_relaxed(led + BCM6858_LPORT_LED_CNTRL);
		sel = readl_relaxed(led + BCM6858_LPORT_LED_SEL);
		enc = readl_relaxed(led + BCM6858_LPORT_LED_ENC);
		if (p == 0U) {
			p0_cntrl_def = cntrl;
			p0_sel_def = sel;
			p0_enc_def = enc;
		}

		/* Combined link+activity mode on LED0..2; ensure RX/TX activity enabled */
		cntrl &= ~BCM6858_LPORT_LED_ACT_SEL_MSK;
		cntrl |= BCM6858_LPORT_LED_RX_ACT_EN | BCM6858_LPORT_LED_TX_ACT_EN;

		sel = (sel & ~BCM6858_LPORT_LED_SPD_MASK) | g3000t_sel;
		enc = (enc & ~BCM6858_LPORT_LED_SPD_MASK) | g3000t_enc;

		writel_relaxed(sel, led + BCM6858_LPORT_LED_SEL);
		writel_relaxed(cntrl, led + BCM6858_LPORT_LED_CNTRL);
		writel_relaxed(enc, led + BCM6858_LPORT_LED_ENC);
	}

	/* Parallel HW LED mode (smode=2) + enable active LPORT LED ports */
	ser = ser_before;
	ser &= ~(BCM6858_LPORT_LED_SMODE_MSK | BCM6858_LPORT_LED_PORT_EN_MSK);
	ser |= (BCM6858_LPORT_LED_SMODE_PAR << BCM6858_LPORT_LED_SMODE_SH) |
	       BCM6858_G3000T_PORT_MAP;
	writel_relaxed(ser, ctrl + BCM6858_LPORT_CTRL_LED_SERIAL);
	wmb();

	dev_info(priv->dev,
		 "LPORT_LED active-low init (p0 def cntrl=0x%04x sel=0x%06x enc=0x%06x -> enc=0x%06x sel=0x%06x, serial=0x%08x->0x%08x blink=0x%08x)\n",
		 p0_cntrl_def, p0_sel_def, p0_enc_def,
		 g3000t_enc, g3000t_sel, ser_before, ser, blink);
}

int bcm6858_lport_init(struct bcm6858_xrdp_priv *priv)
{
	void __iomem *ctrl = priv->lport + BCM6858_LPORT_CTRL;
	void __iomem *intr = priv->lport + BCM6858_LPORT_INTR;
	static const u32 active_lports[] = { 0, 1, 2, 4 };
	unsigned int i;

	/* Mask LPORT_INTR bank 0 & bank 1 (polled MDIO + phylib) */
	writel_relaxed(0xffffffffU, intr + 0x010U);
	writel_relaxed(0xffffffffU, intr + 0x110U);

	/* LPORT_CTRL = 0x210: P4_MODE=1 (XGMII/10G), GPORT_SEL_4=1 (Merlin SerDes) */
	writel_relaxed(BCM6858_LPORT_CTRL_G3000T_VAL,
		       ctrl + BCM6858_LPORT_CTRL_CNTRL);

	/*
	 * Program LPORT_MAB TX WRR arbiter weights (+0x04, verified from stock
	 * lport_init_driver) and hold all MAB channels in reset until link-up:
	 *   Q0 (1G GMII ports 0..2): arb_mode=0, p0=1, p1=1, p2=1 -> 0x00000111
	 *   Q1 (10G XGMII port 4):   arb_mode=0, p0=3             -> 0x00000003
	 */
	writel_relaxed(0x00000111U,
		       priv->lport + BCM6858_LPORT_MAB_Q0 + BCM6858_MAB_TX_WRR_CTRL);
	writel_relaxed(0x00000003U,
		       priv->lport + BCM6858_LPORT_MAB_Q1 + BCM6858_MAB_TX_WRR_CTRL);
	writel_relaxed(0x00011f1fU,
		       priv->lport + BCM6858_LPORT_MAB_Q0 + BCM6858_MAB_CNTRL);
	writel_relaxed(0x00011f1fU,
		       priv->lport + BCM6858_LPORT_MAB_Q1 + BCM6858_MAB_CNTRL);
	wmb();

	/* Bring up internal QEGPHY (eth0..eth2 on MDIO 1..3, port 3 powered down) */
	(void)bcm6858_qegphy_init(priv);

	/* Initialize XLMAC defaults & keep ports disabled until ndo_open / link up */
	for (i = 0; i < ARRAY_SIZE(active_lports); i++) {
		u32 p = active_lports[i];
		u64 rx_ctrl;

		bcm6858_lport_port_enable(priv, p, false);

		/*
		 * Keep STRIP_CRC = 0 (matching stock lport_init_driver):
		 * BBH_RX has CRCOMITDIS=0 & MINPKT0=64, so stripping FCS in
		 * XLMAC would double-strip every frame and drop all 64B frames!
		 */
		rx_ctrl = bcm6858_xlmac_read64(priv, p, BCM6858_XLMAC_RX_CTRL);
		rx_ctrl &= ~(BCM6858_XLMAC_RX_STRIP_CRC |
			     BCM6858_XLMAC_RX_RUNT_TH_MSK);
		rx_ctrl |= (64ULL << BCM6858_XLMAC_RX_RUNT_TH_SH);
		bcm6858_xlmac_write64(priv, p, BCM6858_XLMAC_RX_CTRL, rx_ctrl);

		bcm6858_lport_port_set_mtu(priv, p, 1536U);
		bcm6858_lport_port_set_speed(priv, p,
					     p == 4U ? SPEED_10000 : SPEED_1000,
					     DUPLEX_FULL);
	}

	/* Configure 1G QEGPHY RJ45 active-LOW hardware LEDs (eth0..eth2) */
	bcm6858_lport_leds_init(priv);

	return 0;
}
