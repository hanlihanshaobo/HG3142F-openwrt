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

#include <linux/err.h>
#include <linux/io.h>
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

struct bcm6855_xrdp_priv {
	struct device *dev;
	void __iomem *xrdp;	/* XRDP window, BCM6855_XRDP_SIZE bytes */
	struct resource xrdp_res;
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

	dev_info(dev, "BCM6855 XRDP v%s: window 0x%08llx+0x%llx\n",
		 BCM6855_XRDP_DRV_VERSION,
		 (unsigned long long)res->start,
		 (unsigned long long)resource_size(res));

	if (dump_blocks)
		bcm6855_xrdp_dump_blocks(priv);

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
