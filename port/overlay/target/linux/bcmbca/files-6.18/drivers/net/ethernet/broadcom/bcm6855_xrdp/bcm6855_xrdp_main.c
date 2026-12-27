// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Broadcom BCM6855 (BCM96855) XRDP / Runner host-channel Ethernet driver.
 *
 * Clean-room mainline driver for the FiberHome HG3142F.  It replaces the
 * vendor rdpa/rdd + bcm_enet stack with a pure-source implementation that
 * talks to the XRDP / Runner hardware directly:
 *
 *   - XRDP window 0x82000000 (16 MiB) holds Runner SRAM/register files,
 *     DSPTCHR, BBH_TX/RX, SBPM, FPM, QM/DQM and the XRDP top-level regs.
 *   - Runner is a 6-core microcoded packet processor; the host exchange
 *     with Linux happens through the CPU ring descriptor table (0x82703000)
 *     and the BBH/SBPM blocks.
 *
 * M0 scope: platform driver + read-only block inventory (no hardware writes).
 * Later stages add the host-bridge microcode, RX/TX rings, SBPM/FPM buffer
 * management, UNIMAC ports and MDIO/EGPHY.
 */

#include <linux/delay.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/mii.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/types.h>

#include "bcm6855_xrdp.h"

/* Blocks inside the XRDP window, offset = base - BCM6855_XRDP_PHYS_BASE */
static const struct bcm6855_xrdp_block bcm6855_xrdp_blocks[] = {
	{ "RNR_MEM",	0x82700000UL },
	{ "RNR_INST0",	0x82710000UL },
	{ "RNR_CNTXT0",	0x82718000UL },
	{ "RNR_PRED",	0x8271c000UL },
	{ "RNR_REGS",	0x82800000UL },
	{ "RNR_QUAD",	0x82808400UL },
	{ "DSPTCHR",	0x82880000UL },
	{ "BBH_TX",	0x82890000UL },
	{ "BBH_RX",	0x82898000UL },
	{ "UBUS_MSTR",	0x8289c000UL },
	{ "UBUS_SLV",	0x828a0000UL },
	{ "SBPM",	0x828a1000UL },
	{ "DMA",	0x828a1800UL },
	{ "PSRAM",	0x828a2800UL },
	{ "UNIMAC",	0x828a8000UL },
	{ "EGPHY",	0x828ba204UL },
	{ "SGMII",	0x828ba280UL },
	{ "TCAM",	0x82900000UL },
	{ "HASH",	0x82920000UL },
	{ "BAC_IF",	0x82940000UL },
	{ "NATC",	0x82950000UL },
	{ "FPM",	0x82a00000UL },
	{ "QM",		0x82c00000UL },
	{ "DQM",	0x82c80000UL },
	{ "XRDP_REG",	0x82d00000UL },
};

static bool dump_blocks = true;
module_param(dump_blocks, bool, 0444);
MODULE_PARM_DESC(dump_blocks,
		 "Dump the first word of each XRDP sub-block on probe (read-only)");

static bool dump_detail = true;
module_param(dump_detail, bool, 0444);
MODULE_PARM_DESC(dump_detail,
		 "Dump CPU ring descriptors and RNR core registers on probe (read-only)");

static bool probe_mdio = true;
module_param(probe_mdio, bool, 0444);
MODULE_PARM_DESC(probe_mdio,
		 "Read PHY IDs over the MDIO_V1 bus on probe (read-only)");

static bool init_phy = true;
module_param(init_phy, bool, 0444);
MODULE_PARM_DESC(init_phy,
		 "Reset/init the four internal EGPHYs and start auto-negotiation");

struct bcm6855_xrdp_priv {
	struct device *dev;
	void __iomem *xrdp;	/* XRDP window, BCM6855_XRDP_SIZE bytes */
	struct resource xrdp_res;
	void __iomem *mdio;	/* MDIO_V1 at 0xff802060 */
	void __iomem *qegphy;	/* QEGPHY ctrl at 0x828ba20c */
};

static void bcm6855_xrdp_dump_blocks(struct bcm6855_xrdp_priv *priv)
{
	size_t i;

	for (i = 0; i < ARRAY_SIZE(bcm6855_xrdp_blocks); i++) {
		const struct bcm6855_xrdp_block *blk = &bcm6855_xrdp_blocks[i];
		u32 off = blk->base - BCM6855_XRDP_PHYS_BASE;
		u32 val;

		if (off >= resource_size(&priv->xrdp_res))
			continue;

		val = readl(priv->xrdp + off);
		dev_dbg(priv->dev, "%-12s @0x%08x = 0x%08x\n",
			blk->name, blk->base, val);
		pr_info("%s: %-12s @0x%08x = 0x%08x\n",
			BCM6855_XRDP_DRV_NAME, blk->name, blk->base, val);
	}
}

static void bcm6855_xrdp_dump_rings(struct bcm6855_xrdp_priv *priv)
{
	u32 base = BCM6855_CPU_RING_BASE - BCM6855_XRDP_PHYS_BASE;
	u32 i;

	for (i = 0; i < BCM6855_CPU_RING_MAX; i++) {
		void __iomem *p = priv->xrdp + base + i * BCM6855_CPU_RING_DESC_SIZE;
		u32 w0 = readl(p);
		u32 w1 = readl(p + 4);
		u32 w2 = readl(p + 8);
		u32 w3 = readl(p + 12);

		if (!w0 && !w1 && !w2 && !w3)
			continue;
		pr_info("%s: ring[%02u] %08x %08x %08x %08x\n",
			BCM6855_XRDP_DRV_NAME, i, w0, w1, w2, w3);
	}
}

static void bcm6855_xrdp_dump_rnr(struct bcm6855_xrdp_priv *priv)
{
	u32 base = BCM6855_RNR_REGS_BASE - BCM6855_XRDP_PHYS_BASE;
	u32 core;

	for (core = 0; core < BCM6855_RNR_CORES; core++) {
		void __iomem *p = priv->xrdp + base + core * BCM6855_RNR_REGS_STRIDE;
		u32 gctl = readl(p + BCM6855_RNR_GLOBAL_CTRL);
		u32 gen = readl(p + BCM6855_RNR_GEN_CFG);
		u32 ddr = readl(p + BCM6855_RNR_DDR_CFG);
		u32 psram = readl(p + BCM6855_RNR_PSRAM_CFG);
		u32 pc = readl(p + BCM6855_RNR_PC_STS);

		pr_info("%s: rnr%u gctl=%08x gen=%08x ddr=%08x psram=%08x pc=%08x\n",
			BCM6855_XRDP_DRV_NAME, core, gctl, gen, ddr, psram, pc);
	}
}

static int bcm6855_xrdp_mdio_read(struct bcm6855_xrdp_priv *priv, int addr,
				  int reg, u16 *val)
{
	u32 cfg, cmd;
	int retry;

	if (!priv->mdio)
		return -ENODEV;

	cfg = readl(priv->mdio + BCM6855_MDIO_CFG);
	cfg |= BCM6855_MDIO_CFG_C22 | BCM6855_MDIO_CFG_FREERUN;
	writel(cfg, priv->mdio + BCM6855_MDIO_CFG);

	cmd = BCM6855_MDIO_CMD_OP_R22 |
	      (((u32)addr & 0x1fU) << 21) |
	      (((u32)reg & 0x1fU) << 16) |
	      BCM6855_MDIO_CMD_BUSY;
	writel(cmd, priv->mdio + BCM6855_MDIO_CMD);

	retry = 2000;
	do {
		cmd = readl(priv->mdio + BCM6855_MDIO_CMD);
		if (!(cmd & BCM6855_MDIO_CMD_BUSY))
			break;
		udelay(10);
	} while (--retry);

	if (!retry)
		return -ETIMEDOUT;
	if (cmd & BCM6855_MDIO_CMD_FAIL)
		return -EIO;

	*val = cmd & 0xffffU;
	return 0;
}

static void bcm6855_xrdp_probe_mdio(struct bcm6855_xrdp_priv *priv)
{
	int addr;

	for (addr = 1; addr <= 6; addr++) {
		u16 id1 = 0, id2 = 0, bmsr = 0;
		int r1, r2, r3;

		r1 = bcm6855_xrdp_mdio_read(priv, addr, MII_PHYSID1, &id1);
		r2 = bcm6855_xrdp_mdio_read(priv, addr, MII_PHYSID2, &id2);
		r3 = bcm6855_xrdp_mdio_read(priv, addr, MII_BMSR, &bmsr);
		if (r1 || r2)
			continue;
		pr_info("%s: mdio%02d id=0x%04x%04x bmsr=0x%04x%s\n",
			BCM6855_XRDP_DRV_NAME, addr, id1, id2, bmsr,
			r3 ? " (bmsr read failed)" : "");
	}
}

static int bcm6855_xrdp_mdio_write(struct bcm6855_xrdp_priv *priv, int addr,
				   int reg, u16 val)
{
	u32 cfg, cmd;
	int retry;

	if (!priv->mdio)
		return -ENODEV;

	cfg = readl(priv->mdio + BCM6855_MDIO_CFG);
	cfg |= BCM6855_MDIO_CFG_C22 | BCM6855_MDIO_CFG_FREERUN;
	writel(cfg, priv->mdio + BCM6855_MDIO_CFG);

	cmd = BCM6855_MDIO_CMD_OP_W22 |
	      (((u32)addr & 0x1fU) << 21) |
	      (((u32)reg & 0x1fU) << 16) |
	      (u32)val | BCM6855_MDIO_CMD_BUSY;
	writel(cmd, priv->mdio + BCM6855_MDIO_CMD);

	retry = 2000;
	do {
		cmd = readl(priv->mdio + BCM6855_MDIO_CMD);
		if (!(cmd & BCM6855_MDIO_CMD_BUSY))
			break;
		udelay(10);
	} while (--retry);

	if (!retry)
		return -ETIMEDOUT;
	if (cmd & BCM6855_MDIO_CMD_FAIL)
		return -EIO;
	return 0;
}

/* EGPHY RDB (shadow register) access, same encoding as the BCM6855 vendor
 * GPL SDK (phy_drv_6846_egphy.c): exp reg 0x17=0x0f7e/0x15=0, RDB addr 0x1e,
 * data 0x1f, then commit 0x87=0x8000.
 */
static int bcm6855_egphy_rdb_write(struct bcm6855_xrdp_priv *priv, int phy,
				   u16 addr, u16 val)
{
	int ret;

	ret = bcm6855_xrdp_mdio_write(priv, phy, 0x17, 0x0f00 | 0x7e);
	if (ret)
		return ret;
	ret = bcm6855_xrdp_mdio_write(priv, phy, 0x15, 0);
	if (ret)
		return ret;
	ret = bcm6855_xrdp_mdio_write(priv, phy, 0x1e, addr & 0x7fff);
	if (ret)
		return ret;
	ret = bcm6855_xrdp_mdio_write(priv, phy, 0x1f, val);
	if (ret)
		return ret;
	ret = bcm6855_xrdp_mdio_write(priv, phy, 0x1e, 0x0087);
	if (ret)
		return ret;
	return bcm6855_xrdp_mdio_write(priv, phy, 0x1f, 0x8000);
}

/* 1G AFE/DSP calibration sequence (BCM96855) */
static int bcm6855_egphy_afe_init(struct bcm6855_xrdp_priv *priv, int phy)
{
	static const struct {
		u16 reg;
		u16 val;
	} seq[] = {
		{ 0x0028, 0x0c30 },	/* DSP clock enable */
		{ 0x01e5, 0x0000 },	/* AOF off */
		{ 0x01ea, 0x0bcc },	/* 1g AB symmetry Iq */
		{ 0x01eb, 0x005e },	/* BCM96855 */
		{ 0x01e4, 0x233f },	/* LPF BW */
		{ 0x01ec, 0xad40 },	/* RCAL +6LSB */
		{ 0x0125, 0x211b },	/* BCM96855 */
		{ 0x0152, 0x87f6 },	/* rx_on_tune */
		{ 0x0156, 0x017d },	/* EEE 100TX BW */
		{ 0x0166, 0x0015 },	/* FFE zero det */
		{ 0x00b0, 0x0010 },	/* reset R_CAL engine */
		{ 0x00b0, 0x0000 },	/* release */
	};
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(seq); i++) {
		ret = bcm6855_egphy_rdb_write(priv, phy, seq[i].reg, seq[i].val);
		if (ret)
			return ret;
	}
	return 0;
}

/* QEGPHY control block: PLL 125 MHz, bias/power, base_addr=2, release reset.
 * Sequence taken from the BCM6855 vendor SDK (compat/phy_drv_compat.c
 * qegphy_ctrl_init, verified to bring up 1G link on the vendor 4.19 stack).
 */
static void bcm6855_xrdp_qegphy_ctrl_init(struct bcm6855_xrdp_priv *priv)
{
	void __iomem *q = priv->qegphy;
	u32 v;

	if (!q)
		return;

	v = readl(q) | BIT(8);			/* PHY_RESET=1 */
	writel(v, q);
	mdelay(1);

	v = readl(q) | BIT(21);			/* PLL 250MHz */
	writel(v, q);
	mdelay(1);

	v = readl(q) & ~(BIT(6) | BIT(0));	/* global power / bias on */
	writel(v, q);
	mdelay(1);

	v = readl(q) & ~0x1eu;			/* EXT_PWR_DOWN=0: power all 4 ports */
	/* PHY_PHYAD = base_addr = 1 (vendor DT has no base-addr; default 1).
	 * Setting 2 here would shift the quad PHY MDIO addresses to 2..5.
	 */
	v = (v & ~(0x1fu << 12)) | (1u << 12);
	writel(v, q);
	mdelay(1);

	v = readl(q) & ~BIT(21);		/* PLL 125MHz */
	writel(v, q);

	v = readl(q) & ~BIT(8);			/* release reset */
	writel(v, q);
	mdelay(1);

	pr_info("%s: qegphy ctrl=0x%08x\n", BCM6855_XRDP_DRV_NAME, readl(q));
}

static void bcm6855_xrdp_phy_init(struct bcm6855_xrdp_priv *priv)
{
	int addr, i, up;

	bcm6855_xrdp_qegphy_ctrl_init(priv);

	for (addr = 1; addr <= 4; addr++) {
		u16 bmcr = 0;
		int ret;

		ret = bcm6855_xrdp_mdio_read(priv, addr, MII_BMCR, &bmcr);
		if (ret) {
			pr_info("%s: egphy%d bmcr read failed (%d)\n",
				BCM6855_XRDP_DRV_NAME, addr, ret);
			continue;
		}
		/* PHY reset, wait, then re-read */
		ret = bcm6855_xrdp_mdio_write(priv, addr, MII_BMCR, BMCR_RESET);
		msleep(100);
		bmcr = 0;
		bcm6855_xrdp_mdio_read(priv, addr, MII_BMCR, &bmcr);

		bcm6855_xrdp_mdio_write(priv, addr, MII_ADVERTISE, 0x01e1);
		bcm6855_xrdp_mdio_write(priv, addr, MII_CTRL1000, 0x0200);
		ret = bcm6855_egphy_afe_init(priv, addr);

		bmcr &= ~BMCR_PDOWN;
		bmcr |= BMCR_ANENABLE | BMCR_FULLDPLX | BMCR_SPEED1000 |
			BMCR_ANRESTART;
		bcm6855_xrdp_mdio_write(priv, addr, MII_BMCR, bmcr);
		pr_info("%s: egphy%d init%s bmcr=%04x\n",
			BCM6855_XRDP_DRV_NAME, addr, ret ? " (AFE failed)" : "",
			bmcr);
	}

	msleep(300);
	/* 1G autonegotiation can take a couple of seconds */
	for (i = 0; i < 40; i++) {
		up = 0;
		for (addr = 1; addr <= 4; addr++) {
			u16 bmsr = 0;

			bcm6855_xrdp_mdio_read(priv, addr, MII_BMSR, &bmsr);
			bcm6855_xrdp_mdio_read(priv, addr, MII_BMSR, &bmsr);
			if (bmsr & BMSR_LSTATUS)
				up++;
		}
		if (up)
			break;
		msleep(100);
	}
	for (addr = 1; addr <= 4; addr++) {
		u16 bmsr = 0, bmcr = 0, stat1000 = 0;
		int r1, r2;

		/* BMSR link status is latch-low: the 2nd read is the live value */
		r1 = bcm6855_xrdp_mdio_read(priv, addr, MII_BMSR, &bmsr);
		r1 |= bcm6855_xrdp_mdio_read(priv, addr, MII_BMSR, &bmsr);
		r2 = bcm6855_xrdp_mdio_read(priv, addr, MII_BMCR, &bmcr);
		r2 |= bcm6855_xrdp_mdio_read(priv, addr, 0x0a, &stat1000);
		if (r1 || r2)
			continue;
		pr_info("%s: egphy%d link=%s bmsr=%04x bmcr=%04x stat1000=%04x\n",
			BCM6855_XRDP_DRV_NAME, addr,
			(bmsr & BMSR_LSTATUS) ? "up" : "down", bmsr, bmcr,
			stat1000);
	}
}

static int bcm6855_xrdp_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct bcm6855_xrdp_priv *priv;
	struct resource *res;
	void __iomem *regs;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	priv->dev = dev;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res) {
		dev_err(dev, "missing XRDP reg resource\n");
		return -ENODEV;
	}
	priv->xrdp_res = *res;

	regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(regs))
		return PTR_ERR(regs);
	priv->xrdp = regs;
	platform_set_drvdata(pdev, priv);

	priv->mdio = devm_ioremap(dev, BCM6855_MDIO_BASE, BCM6855_MDIO_SIZE);
	priv->qegphy = devm_ioremap(dev, BCM6855_QEGPHY_CTRL_BASE,
				    BCM6855_QEGPHY_CTRL_SIZE);

	dev_info(dev, "BCM6855 XRDP v%s: window 0x%08llx+0x%llx\n",
		 BCM6855_XRDP_DRV_VERSION,
		 (unsigned long long)res->start,
		 (unsigned long long)resource_size(res));

	if (dump_blocks)
		bcm6855_xrdp_dump_blocks(priv);

	if (dump_detail) {
		bcm6855_xrdp_dump_rings(priv);
		bcm6855_xrdp_dump_rnr(priv);
	}

	if (probe_mdio)
		bcm6855_xrdp_probe_mdio(priv);

	if (init_phy)
		bcm6855_xrdp_phy_init(priv);

	return 0;
}

static void bcm6855_xrdp_remove(struct platform_device *pdev)
{
}

static const struct of_device_id bcm6855_xrdp_of_match[] = {
	{ .compatible = "brcm,bcm6855-xrdp", },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, bcm6855_xrdp_of_match);

static struct platform_driver bcm6855_xrdp_driver = {
	.probe	= bcm6855_xrdp_probe,
	.remove	= bcm6855_xrdp_remove,
	.driver	= {
		.name		= BCM6855_XRDP_DRV_NAME,
		.of_match_table	= bcm6855_xrdp_of_match,
	},
};
module_platform_driver(bcm6855_xrdp_driver);

MODULE_AUTHOR("HG3142F OpenWrt port");
MODULE_DESCRIPTION("Broadcom BCM6855 XRDP host-channel Ethernet driver");
MODULE_LICENSE("GPL");
MODULE_VERSION(BCM6855_XRDP_DRV_VERSION);
