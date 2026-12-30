// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Broadcom BCM6856 BPCM/PMC power-up, SGMIIPLUS2 SerDes (internal MDIO 6),
 * and Motorcomm YT8821C (external MDIO 7) board tuning helpers.
 *
 * Pure open-source implementation. BPCM and SGMIIPLUS2 PLL/speed switch
 * sequences match verified TEWA-1108V hardware facts. Three SGMIIPLUS2 AFE/PLL
 * sub-helpers are cleanly isolated with explicit guards until their exact
 * (block, reg, val/mask) sequences are supplied.
 */

#include <linux/bcm6856_xrdp_offload.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/mdio.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/phy.h>

#include "bcm6856_xrdp.h"

/* SGMIIPLUS2 indirect block registers (internal MDIO addr 6) */
#define SGMII_REG_BANK_SEL		0x1fU
#define SGMII_REG_BLK_BASE		0x8000U
#define SGMII_REG_BMCR			0x00U

#define SGMII_BLK_PLL			0x8000U
#define SGMII_BLK_DIG_MODE		0x8300U
#define SGMII_BLK_MISC			0x8340U
#define SGMII_BLK_SGMII_1G		0x8470U

/* Motorcomm YT8821C extended register access (C22 regs 0x1e / 0x1f) */
#define YT8821_EXT_ADDR_REG		0x1eU
#define YT8821_EXT_DATA_REG		0x1fU
#define YT8821_EXT_RSSR			0xa000U
#define YT8821_EXT_CHIP_CONFIG		0xa001U
#define YT8821_EXT_SLEEP_CTRL1		0x0027U
#define YT8821_RSSR_UTP_SPACE		0x0000U
#define YT8821_RSSR_FIBER_BIT		BIT(1)
#define YT8821_SLEEP_SW_BIT		BIT(15)

/* Realtek RTL8221B MMD30 (VEND1) & MMD31 (VEND2) registers */
#define RTL8221B_VND1_SERDES_OPTION	0x697aU
#define RTL8221B_VND1_SERDES_OPT_MASK	0x003fU
#define RTL8221B_VND1_SERDES_2500_SGMII	0x0000U
#define RTL8221B_VND1_SERDES_CMD	0x7587U
#define RTL8221B_VND1_SERDES_CMD_WR	BIT(1)
#define RTL8221B_VND1_SERDES_CMD_BUSY	BIT(0)
#define RTL8221B_VND1_SERDES_ADDR	0x7588U
#define RTL8221B_VND1_SERDES_ADDR_AN	0x0002U
#define RTL8221B_VND1_SERDES_DATA	0x7589U
#define RTL8221B_VND1_SERDES_INBAND_OFF	0x71d0U
#define RTL8221B_VND1_SERDES_PREP	0x75f3U
#define RTL8221B_VND2_PHYCR1		0xa430U
#define RTL8221B_VND2_PHYCR1_PHYAD0_EN	BIT(13)

/* ------------------------------------------------------------------
 * BPCM / PMC master (0xffb20100)
 * ------------------------------------------------------------------ */

static int bcm6856_bpcm_wait(struct bcm6856_xrdp_priv *priv)
{
	ktime_t deadline = ktime_add_us(ktime_get(), 2000);

	for (;;) {
		u32 v = readl_relaxed(priv->bpcm + BCM6856_BPCM_CTRL);

		if (!(v & BIT(28)))
			return (v & BIT(30)) ? -EIO : 0;
		if (ktime_after(ktime_get(), deadline))
			return -ETIMEDOUT;
		cpu_relax();
	}
}

static int bcm6856_bpcm_read_locked(struct bcm6856_xrdp_priv *priv, u32 dev,
				    u32 word, u32 *out)
{
	u32 req, v;
	int ret;

	if (!priv->bpcm)
		return -ENODEV;

	v = readl_relaxed(priv->bpcm + BCM6856_BPCM_CFG);
	req = ((v >> 20) & 0x3ffU) * (dev & 0xffU);
	req |= 0x80000000U | (((dev >> 12) & 3U) << 20) | (word & 0xfffffffU);
	writel_relaxed(req, priv->bpcm + BCM6856_BPCM_CTRL);

	ret = bcm6856_bpcm_wait(priv);
	if (ret)
		return ret;

	*out = readl_relaxed(priv->bpcm + BCM6856_BPCM_READ_DATA);
	return 0;
}

static int bcm6856_bpcm_write_locked(struct bcm6856_xrdp_priv *priv, u32 dev,
				     u32 word, u32 value)
{
	u32 req, v;

	if (!priv->bpcm)
		return -ENODEV;

	v = readl_relaxed(priv->bpcm + BCM6856_BPCM_CFG);
	req = ((v >> 20) & 0x3ffU) * (dev & 0xffU);
	req |= 0x81000000U | (((dev >> 12) & 3U) << 20) | (word & 0xfffffffU);
	writel_relaxed(value, priv->bpcm + BCM6856_BPCM_DATA);
	writel_relaxed(req, priv->bpcm + BCM6856_BPCM_CTRL);

	return bcm6856_bpcm_wait(priv);
}

static int bcm6856_bpcm_read(struct bcm6856_xrdp_priv *priv, u32 dev,
			     u32 word, u32 *out)
{
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&bcm6856_xrdp_reg_lock, flags);
	ret = bcm6856_bpcm_read_locked(priv, dev, word, out);
	spin_unlock_irqrestore(&bcm6856_xrdp_reg_lock, flags);
	return ret;
}

static int bcm6856_bpcm_write(struct bcm6856_xrdp_priv *priv, u32 dev,
			      u32 word, u32 value)
{
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&bcm6856_xrdp_reg_lock, flags);
	ret = bcm6856_bpcm_write_locked(priv, dev, word, value);
	spin_unlock_irqrestore(&bcm6856_xrdp_reg_lock, flags);
	return ret;
}

int bcm6856_do_bpcm_read(u32 dev, u32 word, u32 *out)
{
	struct bcm6856_xrdp_priv *priv;
	unsigned long flags;
	int ret;

	if (!out)
		return -EINVAL;

	spin_lock_irqsave(&bcm6856_xrdp_reg_lock, flags);
	priv = bcm6856_xrdp_reg_priv_locked();
	if (!priv || !priv->bpcm) {
		spin_unlock_irqrestore(&bcm6856_xrdp_reg_lock, flags);
		return -ENODEV;
	}
	ret = bcm6856_bpcm_read_locked(priv, dev, word, out);
	spin_unlock_irqrestore(&bcm6856_xrdp_reg_lock, flags);
	return ret;
}

int bcm6856_do_bpcm_write(u32 dev, u32 word, u32 value)
{
	struct bcm6856_xrdp_priv *priv;
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&bcm6856_xrdp_reg_lock, flags);
	priv = bcm6856_xrdp_reg_priv_locked();
	if (!priv || !priv->bpcm) {
		spin_unlock_irqrestore(&bcm6856_xrdp_reg_lock, flags);
		return -ENODEV;
	}
	ret = bcm6856_bpcm_write_locked(priv, dev, word, value);
	spin_unlock_irqrestore(&bcm6856_xrdp_reg_lock, flags);
	return ret;
}

bool bcm6856_do_rnr_is_powered(int core)
{
	struct bcm6856_xrdp_priv *priv;
	unsigned long flags;
	u32 z0 = 0;
	int ret;

	if (core < 0 || core >= BCM6856_RNR_NUM_CORES)
		return false;
	if (core == 0)
		return true;

	spin_lock_irqsave(&bcm6856_xrdp_reg_lock, flags);
	priv = bcm6856_xrdp_reg_priv_locked();
	if (!priv || !priv->bpcm) {
		spin_unlock_irqrestore(&bcm6856_xrdp_reg_lock, flags);
		return true;
	}
	/* Zone 0 control word = 0x20 ((0 + 4) * 8); BIT(26) = pwr_on_state */
	ret = bcm6856_bpcm_read_locked(priv, BCM6856_BPCM_DEV_RNR_BASE + (u32)core,
				       0x20U, &z0);
	spin_unlock_irqrestore(&bcm6856_xrdp_reg_lock, flags);

	return (ret == 0) && !!(z0 & BIT(26));
}

static void bcm6856_bpcm_power_on_zone(struct bcm6856_xrdp_priv *priv,
				       u32 dev, int index)
{
	u32 word = ((u32)(index + 4) * 8U) & ~7U;
	u32 val;

	if (bcm6856_bpcm_read(priv, dev, word, &val))
		return;

	if ((((val >> 24) >> 2) & 1U) == 0) {
		val = (val & 0xffffe0ffU) | 0x1d00U;
		bcm6856_bpcm_write(priv, dev, word, val);
	}
}

static void bcm6856_bpcm_power_on_device(struct bcm6856_xrdp_priv *priv,
					 u32 dev)
{
	u32 caps = 0;
	int i, n;

	if (bcm6856_bpcm_read(priv, dev, 1, &caps))
		return;

	n = min_t(int, caps & 0xff, 32);
	for (i = 0; i < n; i++)
		bcm6856_bpcm_power_on_zone(priv, dev, i);
}

int bcm6856_bpcm_power_sgmii(struct bcm6856_xrdp_priv *priv)
{
	u32 val = 0;
	int ret;

	if (!priv->bpcm) {
		dev_dbg(priv->dev,
			"BPCM base not mapped; assuming WAN/SGMII powered by bootloader\n");
		return 0;
	}

	bcm6856_bpcm_power_on_device(priv, BCM6856_BPCM_DEV_WAN_SGMII);
	usleep_range(100, 200);

	ret = bcm6856_bpcm_read(priv, BCM6856_BPCM_DEV_WAN_SGMII,
				BCM6856_BPCM_SGMII_CFG_REG, &val);
	if (ret) {
		dev_warn(priv->dev, "BPCM 0x1013 reg 0x10 read failed: %d\n",
			 ret);
		return ret;
	}

	if (!(val & BCM6856_BPCM_SGMII_Z2_RST_N)) {
		val |= BCM6856_BPCM_SGMII_Z2_RST_N;
		ret = bcm6856_bpcm_write(priv, BCM6856_BPCM_DEV_WAN_SGMII,
					 BCM6856_BPCM_SGMII_CFG_REG, val);
		if (ret) {
			dev_warn(priv->dev,
				 "BPCM 0x1013 reg 0x10 write failed: %d\n",
				 ret);
			return ret;
		}
		usleep_range(1000, 1500);
	}

	return 0;
}

/* ------------------------------------------------------------------
 * SGMIIPLUS2 indirect MDIO 6 access
 * ------------------------------------------------------------------ */

int bcm6856_sgmii_read(struct bcm6856_xrdp_priv *priv, u16 reg)
{
	int ret;

	mutex_lock(&priv->sgmii_lock);
	if (!(reg & SGMII_REG_BLK_BASE)) {
		ret = bcm6856_mdio5_read_c22(&priv->mdio,
					     BCM6856_SGMII_MDIO_ADDR, reg);
		goto out;
	}

	ret = bcm6856_mdio5_write_c22(&priv->mdio, BCM6856_SGMII_MDIO_ADDR,
				      SGMII_REG_BANK_SEL, reg & 0xfff0U);
	if (ret)
		goto out;

	ret = bcm6856_mdio5_read_c22(&priv->mdio, BCM6856_SGMII_MDIO_ADDR,
				     0x10U | (reg & 0xfU));
	bcm6856_mdio5_write_c22(&priv->mdio, BCM6856_SGMII_MDIO_ADDR,
				SGMII_REG_BANK_SEL, SGMII_REG_BLK_BASE);

out:
	mutex_unlock(&priv->sgmii_lock);
	return ret;
}

int bcm6856_sgmii_write(struct bcm6856_xrdp_priv *priv, u16 reg, u16 val)
{
	int ret;

	mutex_lock(&priv->sgmii_lock);
	if (!(reg & SGMII_REG_BLK_BASE)) {
		ret = bcm6856_mdio5_write_c22(&priv->mdio,
					      BCM6856_SGMII_MDIO_ADDR,
					      reg, val);
		goto out;
	}

	ret = bcm6856_mdio5_write_c22(&priv->mdio, BCM6856_SGMII_MDIO_ADDR,
				      SGMII_REG_BANK_SEL, reg & 0xfff0U);
	if (ret)
		goto out;

	ret = bcm6856_mdio5_write_c22(&priv->mdio, BCM6856_SGMII_MDIO_ADDR,
				      0x10U | (reg & 0xfU), val);
	bcm6856_mdio5_write_c22(&priv->mdio, BCM6856_SGMII_MDIO_ADDR,
				SGMII_REG_BANK_SEL, SGMII_REG_BLK_BASE);

out:
	mutex_unlock(&priv->sgmii_lock);
	return ret;
}

static int bcm6856_sgmii_wait_pll_lock(struct bcm6856_xrdp_priv *priv)
{
	void __iomem *sgmii = bcm6856_sgmii_regs(priv);
	int i;

	for (i = 0; i < 20; i++) {
		u32 stat = readl_relaxed(sgmii + BCM6856_SGMII_STAT);

		if (stat & BCM6856_SGMII_STAT_PLL_LOCK) {
			priv->sgmii_pll_locked = true;
			return 0;
		}
		usleep_range(1000, 1200);
	}

	priv->sgmii_pll_locked = false;
	return -ETIMEDOUT;
}

struct bcm6856_sgmii_pair {
	u8 reg;
	u16 val;
};

/* Must be called with priv->sgmii_lock held */
static int bcm6856_sgmii_write_pairs(struct bcm6856_xrdp_priv *priv,
				     const struct bcm6856_sgmii_pair *pairs,
				     size_t count)
{
	size_t i;
	int ret;

	for (i = 0; i < count; i++) {
		ret = bcm6856_mdio5_write_c22(&priv->mdio,
					      BCM6856_SGMII_MDIO_ADDR,
					      pairs[i].reg, pairs[i].val);
		if (ret)
			return ret;
	}
	return 0;
}

/*
 * Verified from stock vmlinux-4.19.183.elf + GPL phy_drv_sgmii_plus2.c:
 * 50 MHz refclk, 6.25 GHz VCO configuration for BCM6856 SGMIIPLUS2.
 */
static int bcm6856_sgmii_refclk50m_vco6p25g(struct bcm6856_xrdp_priv *priv)
{
	static const struct bcm6856_sgmii_pair seq[] = {
		{ 0x1f, 0x8300 },
		{ 0x18, 0xc000 },
		{ 0x1f, 0x8050 },
		{ 0x10, 0x5740 },
		{ 0x11, 0x01d0 },
		{ 0x12, 0x19f0 },
		{ 0x13, 0xaab0 },
		{ 0x14, 0x8821 },
		{ 0x15, 0x0044 },
		{ 0x16, 0x8000 },
		{ 0x17, 0x0872 },
		{ 0x18, 0x0000 },
		{ 0x1f, 0x8000 },
	};

	return bcm6856_sgmii_write_pairs(priv, seq, ARRAY_SIZE(seq));
}

static int bcm6856_sgmii_toggle_pll75(struct bcm6856_xrdp_priv *priv)
{
	static const struct bcm6856_sgmii_pair seq[] = {
		{ 0x1f, 0x8100 },
		{ 0x16, 0x0020 },
		{ 0x1f, 0x8050 },
		{ 0x14, 0x8021 },
		{ 0x14, 0x8821 },
		{ 0x1f, 0x8000 },
	};

	return bcm6856_sgmii_write_pairs(priv, seq, ARRAY_SIZE(seq));
}

static int bcm6856_sgmii_disable_afe_limit_amp(struct bcm6856_xrdp_priv *priv)
{
	static const struct bcm6856_sgmii_pair seq[] = {
		{ 0x1f, 0x8480 },
		{ 0x12, 0x83f8 },
		{ 0x1f, 0x8000 },
	};

	return bcm6856_sgmii_write_pairs(priv, seq, ARRAY_SIZE(seq));
}

int bcm6856_sgmii_init(struct bcm6856_xrdp_priv *priv)
{
	void __iomem *sgmii = bcm6856_sgmii_regs(priv);
	u32 ctrl;
	int ret, bmcr;

	ret = bcm6856_bpcm_power_sgmii(priv);
	if (ret)
		return ret;

	/*
	 * Exact stock vmlinux _phy_drv_init() sequence: start from 0 so upper
	 * strap/CFE bits (0x01090000) are cleared, set PRTAD=6 (0x00000600),
	 * pulse RESET_PLL|RESET_MDIOREGS|SERDES_RESET (0x38), then release.
	 */
	ctrl = (BCM6856_SGMII_MDIO_ADDR << BCM6856_SGMII_CTRL_PRTAD_SHIFT);
	writel_relaxed(ctrl, sgmii + BCM6856_SGMII_CTRL);
	usleep_range(1000, 1500);

	ctrl = (ctrl & ~0x3bU) | BCM6856_SGMII_CTRL_RST_MASK;
	writel_relaxed(ctrl, sgmii + BCM6856_SGMII_CTRL);
	usleep_range(1000, 1500);

	ctrl &= ~BCM6856_SGMII_CTRL_RST_MASK;
	writel_relaxed(ctrl, sgmii + BCM6856_SGMII_CTRL);
	usleep_range(1000, 1500);

	ret = bcm6856_sgmii_wait_pll_lock(priv);
	bmcr = bcm6856_sgmii_read(priv, 0x0000U);
	if (ret)
		dev_warn(priv->dev,
			 "SGMIIPLUS2 PLL lock timeout (ctrl=0x%08x stat=0x%08x bmcr=%d)\n",
			 readl_relaxed(sgmii + BCM6856_SGMII_CTRL),
			 readl_relaxed(sgmii + BCM6856_SGMII_STAT), bmcr);
	else
		dev_info(priv->dev,
			 "SGMIIPLUS2 PLL locked (ctrl=0x%08x stat=0x%08x bmcr=0x%04x)\n",
			 readl_relaxed(sgmii + BCM6856_SGMII_CTRL),
			 readl_relaxed(sgmii + BCM6856_SGMII_STAT),
			 bmcr & 0xffff);

	return ret;
}

int bcm6856_sgmii_set_speed(struct bcm6856_xrdp_priv *priv, int speed)
{
	static const struct bcm6856_sgmii_pair disable_pll[] = {
		{ 0x1f, 0x8000 },
		{ 0x10, 0x0c2f },
	};
	static const struct bcm6856_sgmii_pair speed_2500[] = {
		{ 0x1f, 0x8300 },
		{ 0x10, 0x0101 },
		{ 0x18, 0xc010 },
		{ 0x1f, 0x8340 },
		{ 0x1a, 0x0001 },
		{ 0x1f, 0x8000 },
	};
	static const struct bcm6856_sgmii_pair speed_sgmii_os5[] = {
		{ 0x1f, 0x8300 },
		{ 0x10, 0x0100 },
		{ 0x1f, 0x8470 },
		{ 0x13, 0x1251 },
		{ 0x1f, 0x8340 },
		{ 0x1a, 0x0003 },
		{ 0x1f, 0x8000 },
	};
	static const struct bcm6856_sgmii_pair enable_pll[] = {
		{ 0x1f, 0x8000 },
		{ 0x10, 0x2c2f },
	};
	u16 bmcr;
	int ret;

	if (speed != SPEED_2500 && speed != SPEED_1000 &&
	    speed != SPEED_100 && speed != SPEED_10)
		return -EINVAL;

	mutex_lock(&priv->sgmii_lock);

	/* a) Reset SerDes digital block */
	ret = bcm6856_mdio5_write_c22(&priv->mdio, BCM6856_SGMII_MDIO_ADDR,
				      SGMII_REG_BMCR, 0x8000U);
	if (ret)
		goto out;
	msleep(10);

	/* b) disable_pll */
	ret = bcm6856_sgmii_write_pairs(priv, disable_pll,
					ARRAY_SIZE(disable_pll));
	if (ret)
		goto out;

	/* c) refclk50m_vco6p25g */
	ret = bcm6856_sgmii_refclk50m_vco6p25g(priv);
	if (ret)
		goto out;

	/* d) toggle_pll75 */
	ret = bcm6856_sgmii_toggle_pll75(priv);
	if (ret)
		goto out;

	/* e) disable_afe_limit_amp */
	ret = bcm6856_sgmii_disable_afe_limit_amp(priv);
	if (ret)
		goto out;

	priv->sgmii_tuning_complete = true;

	/* f) Speed config (2500BASE-X/HSGMII vs SGMII os5) */
	if (speed == SPEED_2500) {
		ret = bcm6856_sgmii_write_pairs(priv, speed_2500,
						ARRAY_SIZE(speed_2500));
		bmcr = 0x0140U;
	} else {
		ret = bcm6856_sgmii_write_pairs(priv, speed_sgmii_os5,
						ARRAY_SIZE(speed_sgmii_os5));
		if (speed == SPEED_1000)
			bmcr = 0x0140U;
		else if (speed == SPEED_100)
			bmcr = 0x2100U;
		else
			bmcr = 0x0100U;
	}
	if (ret)
		goto out;

	ret = bcm6856_mdio5_write_c22(&priv->mdio, BCM6856_SGMII_MDIO_ADDR,
				      SGMII_REG_BMCR, bmcr);
	if (ret)
		goto out;

	/* g) enable_pll */
	ret = bcm6856_sgmii_write_pairs(priv, enable_pll,
					ARRAY_SIZE(enable_pll));
	if (ret)
		goto out;

	msleep(20);
	ret = bcm6856_sgmii_wait_pll_lock(priv);
	priv->last_sgmii_speed = speed;

out:
	mutex_unlock(&priv->sgmii_lock);
	if (!ret) {
		int xgxs = bcm6856_sgmii_read(priv, 0x8122U);

		dev_info(priv->dev,
			 "SGMIIPLUS2 speed -> %d Mbps (pll_lock=%d xgxs=0x%04x)\n",
			 speed, priv->sgmii_pll_locked ? 1 : 0,
			 xgxs >= 0 ? (xgxs & 0xffff) : 0xffff);
	} else {
		dev_warn(priv->dev, "SGMIIPLUS2 speed %d Mbps failed: %d\n",
			 speed, ret);
	}
	return ret;
}

/* ------------------------------------------------------------------
 * Motorcomm YT8821C (PHY ID 0x4f51ea19) board tuning
 * ------------------------------------------------------------------ */

static int yt8821_ext_read_unlocked(struct phy_device *phydev, u16 reg)
{
	int ret;

	ret = __phy_write(phydev, YT8821_EXT_ADDR_REG, reg);
	if (ret < 0)
		return ret;
	return __phy_read(phydev, YT8821_EXT_DATA_REG);
}

static int yt8821_ext_write_unlocked(struct phy_device *phydev, u16 reg, u16 val)
{
	int ret;

	ret = __phy_write(phydev, YT8821_EXT_ADDR_REG, reg);
	if (ret < 0)
		return ret;
	return __phy_write(phydev, YT8821_EXT_DATA_REG, val);
}

static int bcm6856_yt8821_apply_tuning_unlocked(struct phy_device *phydev)
{
	static const struct {
		u16 reg;
		u16 val;
	} utp_afe[] = {
		{ 0x034eU, 0x8008U },
		{ 0x04d2U, 0x5200U },
		{ 0x04d3U, 0x5200U },
		{ 0x0372U, 0x5a3cU },
		{ 0x0336U, 0xaa0aU },
		{ 0x0340U, 0x3022U },
	};
	int i, val, ret;

	/* Select UTP register space */
	ret = yt8821_ext_write_unlocked(phydev, YT8821_EXT_RSSR,
					YT8821_RSSR_UTP_SPACE);
	if (ret < 0)
		return ret;

	for (i = 0; i < ARRAY_SIZE(utp_afe); i++) {
		ret = yt8821_ext_write_unlocked(phydev, utp_afe[i].reg,
						utp_afe[i].val);
		if (ret < 0)
			return ret;
	}

	/*
	 * Select AUTO_BX2500_SGMII (bits [2:0] = 0) via RMW so upper bits
	 * (including active-low SW_RST) remain untouched.
	 */
	val = yt8821_ext_read_unlocked(phydev, YT8821_EXT_CHIP_CONFIG);
	if (val < 0)
		return val;
	ret = yt8821_ext_write_unlocked(phydev, YT8821_EXT_CHIP_CONFIG,
					(u16)(val & ~0x0007U));
	if (ret < 0)
		return ret;

	/* Disable SerDes/fiber auto-negotiation (0xa000 |= BIT(1), BMCR &= ~AN) */
	val = yt8821_ext_read_unlocked(phydev, YT8821_EXT_RSSR);
	if (val < 0)
		return val;
	ret = yt8821_ext_write_unlocked(phydev, YT8821_EXT_RSSR,
					val | YT8821_RSSR_FIBER_BIT);
	if (ret < 0)
		return ret;

	val = __phy_read(phydev, MII_BMCR);
	if (val < 0) {
		(void)yt8821_ext_write_unlocked(phydev, YT8821_EXT_RSSR,
						YT8821_RSSR_UTP_SPACE);
		return val;
	}
	ret = __phy_write(phydev, MII_BMCR, val & ~BMCR_ANENABLE);
	if (ret < 0) {
		(void)yt8821_ext_write_unlocked(phydev, YT8821_EXT_RSSR,
						YT8821_RSSR_UTP_SPACE);
		return ret;
	}

	/* Return to UTP register space and disable auto-sleep */
	ret = yt8821_ext_write_unlocked(phydev, YT8821_EXT_RSSR,
					YT8821_RSSR_UTP_SPACE);
	if (ret < 0)
		return ret;

	val = yt8821_ext_read_unlocked(phydev, YT8821_EXT_SLEEP_CTRL1);
	if (val < 0)
		return val;
	return yt8821_ext_write_unlocked(phydev, YT8821_EXT_SLEEP_CTRL1,
					 val & ~YT8821_SLEEP_SW_BIT);
}

static int bcm6856_yt8821_phy_fixup(struct phy_device *phydev)
{
	int ret;

	phy_lock_mdio_bus(phydev);
	ret = bcm6856_yt8821_apply_tuning_unlocked(phydev);
	phy_unlock_mdio_bus(phydev);
	return ret;
}

/*
 * Note: mainline drivers/net/phy/motorcomm.c yt8821_config_init() asserts
 * reset-gpios *after* phy_scan_fixups(). We register the UID fixup as a
 * fallback (e.g. genphy), and also call bcm6856_yt8821_apply_board_tuning()
 * right after of_phy_connect() / phy_init_hw() completes.
 */
int bcm6856_yt8821_apply_board_tuning(struct phy_device *phydev)
{
	int ret;

	if (!phydev || phydev->phy_id != BCM6856_YT8821_PHY_ID)
		return 0;

	phy_lock_mdio_bus(phydev);
	ret = bcm6856_yt8821_apply_tuning_unlocked(phydev);
	phy_unlock_mdio_bus(phydev);

	if (!ret)
		phydev->rate_matching = RATE_MATCH_NONE;

	if (ret)
		phydev_warn(phydev, "TEWA-1108V YT8821C tuning failed: %d\n",
			    ret);
	else
		phydev_info(phydev,
			    "TEWA-1108V YT8821C UTP AFE tuning applied (AUTO_BX2500_SGMII)\n");

	return ret;
}

static u32 bcm6856_phy_get_id(struct phy_device *phydev)
{
	u32 id;

	if (!phydev)
		return 0;
	if (!phydev->is_c45)
		return phydev->phy_id;

	id = phydev->c45_ids.device_ids[MDIO_MMD_PMAPMD];
	if (id && id != 0xffffffffU)
		return id;

	if (phydev->mdio.bus && phydev->mdio.bus->read_c45) {
		int id1 = phy_read_mmd(phydev, MDIO_MMD_PMAPMD, MDIO_PKGID1);
		int id2 = phy_read_mmd(phydev, MDIO_MMD_PMAPMD, MDIO_PKGID2);

		if (id1 >= 0 && id2 >= 0) {
			id = ((u32)id1 << 16) | (u32)id2;
			if (id && id != 0xffffffffU)
				return id;
		}
	}

	return phydev->phy_id;
}

static bool bcm6856_phy_is_rtl8221b(struct phy_device *phydev)
{
	u32 id = bcm6856_phy_get_id(phydev);

	return (id & BCM6856_RTL8221B_PHY_ID_MASK) == BCM6856_RTL8221B_PHY_ID_BASE;
}

/*
 * Realtek RTL8221B board tuning verified against stock TEWA-1108V U-Boot
 * (fdt_68560NWVEYTDL2 + EXT_RTL8221B):
 *   - Select 2500BASE-X / SGMII auto-switching (MMD30:0x697a[5:0] = 0)
 *   - Disable SerDes in-band auto-negotiation (MMD30:0x7588=0x0002,
 *     0x7589=0x71d0, 0x7587=0x0003) to match BCM6856 SGMIIPLUS2 fixed speed
 *   - Disable MDIO broadcast addr 0 (MMD31:0xa430 bit 13)
 *   - Set rate_matching = RATE_MATCH_NONE so adjust_link switches SGMIIPLUS2
 */
static int bcm6856_rtl8221b_apply_board_tuning(struct phy_device *phydev)
{
	int val, ret;

	ret = phy_modify_mmd(phydev, MDIO_MMD_VEND1, RTL8221B_VND1_SERDES_PREP,
			     BIT(0), 0);
	if (ret < 0)
		goto out;

	ret = phy_modify_mmd(phydev, MDIO_MMD_VEND1,
			     RTL8221B_VND1_SERDES_OPTION,
			     RTL8221B_VND1_SERDES_OPT_MASK,
			     RTL8221B_VND1_SERDES_2500_SGMII);
	if (ret < 0)
		goto out;

	ret = phy_write_mmd(phydev, MDIO_MMD_VEND1, 0x6a04U, 0x0503U);
	if (ret < 0)
		goto out;
	ret = phy_write_mmd(phydev, MDIO_MMD_VEND1, 0x6f10U, 0xd455U);
	if (ret < 0)
		goto out;
	ret = phy_write_mmd(phydev, MDIO_MMD_VEND1, 0x6f11U, 0x8020U);
	if (ret < 0)
		goto out;

	/* Disable SerDes in-band auto-negotiation for BCM6856 SGMIIPLUS2 */
	ret = phy_write_mmd(phydev, MDIO_MMD_VEND1, RTL8221B_VND1_SERDES_ADDR,
			    RTL8221B_VND1_SERDES_ADDR_AN);
	if (ret < 0)
		goto out;
	ret = phy_write_mmd(phydev, MDIO_MMD_VEND1, RTL8221B_VND1_SERDES_DATA,
			    RTL8221B_VND1_SERDES_INBAND_OFF);
	if (ret < 0)
		goto out;
	ret = phy_write_mmd(phydev, MDIO_MMD_VEND1, RTL8221B_VND1_SERDES_CMD,
			    RTL8221B_VND1_SERDES_CMD_WR |
			    RTL8221B_VND1_SERDES_CMD_BUSY);
	if (ret < 0)
		goto out;

	ret = phy_read_mmd_poll_timeout(phydev, MDIO_MMD_VEND1,
					RTL8221B_VND1_SERDES_CMD, val,
					!(val & RTL8221B_VND1_SERDES_CMD_BUSY),
					1000, 100000, false);
	if (ret < 0)
		goto out;

	/* Disable MDIO broadcast address 0 */
	(void)phy_modify_mmd(phydev, MDIO_MMD_VEND2, RTL8221B_VND2_PHYCR1,
			     RTL8221B_VND2_PHYCR1_PHYAD0_EN, 0);

	/*
	 * FiberHome HG5382A3: front-panel LAN1 (2.5G) LED is driven directly by
	 * RTL8221B LED0. Stock reset mask (0xd032=0x0003) only lights 10M links;
	 * enable 10M/100M/1G/2.5G link + traffic blink (Mode A, active-low).
	 */
	if (of_machine_is_compatible("fiberhome,hg5382a3") ||
	    of_machine_is_compatible("fh,hg5382a3")) {
		ret = phy_write_mmd(phydev, MDIO_MMD_VEND2, 0xd032U, 0x00a7U);
		if (ret < 0)
			goto out;
		(void)phy_modify_mmd(phydev, MDIO_MMD_VEND2, 0xd040U,
				     BIT(5), BIT(0));
		(void)phy_modify_mmd(phydev, MDIO_MMD_VEND2, 0xd044U,
				     BIT(4) | BIT(0), BIT(4));
	}

	phydev->rate_matching = RATE_MATCH_NONE;

out:
	if (ret)
		phydev_warn(phydev, "TEWA-1108V RTL8221B tuning failed: %d\n",
			    ret);
	else
		phydev_info(phydev,
			    "TEWA-1108V RTL8221B SerDes tuning applied (2500BASE-X/SGMII, inband AN off, c45=%d)\n",
			    phydev->is_c45 ? 1 : 0);

	return ret;
}

int bcm6856_ext_phy_apply_board_tuning(struct phy_device *phydev)
{
	if (!phydev)
		return 0;

	if (!phydev->is_c45 && phydev->phy_id == BCM6856_YT8821_PHY_ID)
		return bcm6856_yt8821_apply_board_tuning(phydev);

	if (bcm6856_phy_is_rtl8221b(phydev))
		return bcm6856_rtl8221b_apply_board_tuning(phydev);

	return 0;
}

int bcm6856_yt8821_register_fixup(void)
{
	return phy_register_fixup_for_uid(BCM6856_YT8821_PHY_ID, 0xffffffffU,
					  bcm6856_yt8821_phy_fixup);
}

void bcm6856_yt8821_unregister_fixup(void)
{
	phy_unregister_fixup_for_uid(BCM6856_YT8821_PHY_ID, 0xffffffffU);
}
