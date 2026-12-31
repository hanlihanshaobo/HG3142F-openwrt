// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Broadcom BCM6856 (TEWA-1108V) XRDP multi-port Ethernet platform driver.
 *
 * Pure open-source Linux 6.18.64 driver (zero proprietary binary blobs):
 *   - eth0 (port 5, 2.5G): UNIMAC5 -> SGMIIPLUS2 (MDIO 6) -> YT8821C (MDIO 7)
 *   - eth1 (port 2, 1G):   UNIMAC2 -> internal QEGPHY (MDIO 3)
 *   - eth2 (port 1, 1G):   UNIMAC1 -> internal QEGPHY (MDIO 2)
 *   - eth3 (port 0, 1G):   UNIMAC0 -> internal QEGPHY (MDIO 1)
 *
 * Attaches cleanly to XRDP Core 0 already started by U-Boot 2026.07 without
 * resetting it, flushes stale RX ring entries, syncs per-port BBH tx_seq,
 * and exposes an optional request_firmware() hook for a future pure-source
 * assembled bcm6856/rnr_host_bridge.bin cold-start image.
 */

#include <linux/bcm6856_xrdp_offload.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/errno.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/firmware.h>
#include <linux/hrtimer.h>
#include <linux/if_vlan.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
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
#include <linux/skbuff.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>
#include <net/checksum.h>

#include "bcm6856_xrdp.h"

static bool load_rnr_fw;
module_param(load_rnr_fw, bool, 0444);
MODULE_PARM_DESC(load_rnr_fw,
		 "Load optional pure-source bcm6856/rnr_host_bridge.bin onto Core 0 on probe (default: false)");

static unsigned int rnr_rx_flow = 0x0400U;
module_param(rnr_rx_flow, uint, 0644);
MODULE_PARM_DESC(rnr_rx_flow,
		 "Initial Runner Core 0 Thread 0 r9 upper-16 rx_flow value (default: 0x0400)");

static DEFINE_MUTEX(bcm6856_offload_lock);
static const struct bcm6856_rnr_offload_ops __rcu *bcm6856_offload_ops;
static DEFINE_MUTEX(bcm6856_pon_ops_lock);
static const struct bcm6856_xrdp_pon_ops __rcu *bcm6856_pon_ops;
static u32 bcm6856_policer_mask;
static struct bcm6856_xrdp_priv *g_bcm6856_xrdp_priv;

/*
 * Global spinlock + priv pointer protecting shared peripheral registers
 * (BPCM master 0xffb20100 and GPIO pinmux 0xff800554) across Ethernet and PON.
 */
DEFINE_SPINLOCK(bcm6856_xrdp_reg_lock);
static struct bcm6856_xrdp_priv *g_bcm6856_xrdp_reg_priv;

struct bcm6856_xrdp_priv *bcm6856_xrdp_reg_priv_locked(void)
{
	return g_bcm6856_xrdp_reg_priv;
}

/* Default TEWA-1108V port table used if DT omits child port nodes */
struct bcm6856_port_def {
	const char *label;
	u32 port_id;
	u32 phy_addr;
	u32 mac_inc;
	phy_interface_t mode;
	bool is_2p5g;
};

static const struct bcm6856_port_def bcm6856_default_ports[] = {
	{ "eth0", 5, 7, 0, PHY_INTERFACE_MODE_SGMII, true  },
	{ "eth1", 2, 3, 1, PHY_INTERFACE_MODE_GMII,  false },
	{ "eth2", 1, 2, 2, PHY_INTERFACE_MODE_GMII,  false },
	{ "eth3", 0, 1, 3, PHY_INTERFACE_MODE_GMII,  false },
};

/*
 * Default GPIO pins muxed to "GPIO" (func 4) when the board DT omits
 * "brcm,gpio-pins" (TEWA-1108V front-panel LEDs, YT8821C reset, reset button).
 */
static const unsigned int bcm6856_default_gpio_pins[] = {
	2, 13, 14, 15, 16, 17, BCM6856_PIN_YT8821_RST, 82,
};

/*
 * Early BPCM power-on for the BCM6856 USB30 domain (device 0x0004).
 * Runs as subsys_initcall strictly on BCM6856 boards with an enabled
 * brcm,bcm4908-usb-phy node so phy-brcm-usb never hits an unpowered block.
 */
#define BCM6856_BPCM_DEV_USB30			0x0004U
#define BCM6856_BPCM_ZONE_CTRL_WORD(z)		((((u32)(z) + 4U) * 8U) & ~7U)
#define BCM6856_BPCM_ZONE_PWR_ON_STATE		BIT(26)
#define BCM6856_BPCM_ZONE_PWR_ON_BITS		0x1d00U
#define BCM6856_BPCM_ZONE_PWR_CTRL_MASK		0x1f00U
#define BCM6856_PHYS_USB_CTRL			0x8000c200UL
#define BCM6856_SIZE_USB_CTRL			0x00000100UL
#define BCM6856_USB_CTRL_SETUP			0x00U
#define BCM6856_USB_CTRL_SETUP_OC_DISABLE	0xf0000000U

static int bcm6856_bpcm_early_wait(void __iomem *bpcm)
{
	int i;

	for (i = 0; i < 2000; i++) {
		u32 v = readl_relaxed(bpcm + BCM6856_BPCM_CTRL);

		if (!(v & BIT(28)))
			return (v & BIT(30)) ? -EIO : 0;
		udelay(1);
	}
	return -ETIMEDOUT;
}

static int bcm6856_bpcm_early_read(void __iomem *bpcm, u32 dev,
				   u32 word, u32 *out)
{
	u32 cfg = readl_relaxed(bpcm + BCM6856_BPCM_CFG);
	u32 req = ((cfg >> 20) & 0x3ffU) * (dev & 0xffU);
	int ret;

	req |= 0x80000000U | (((dev >> 12) & 3U) << 20) | (word & 0xfffffffU);
	writel_relaxed(req, bpcm + BCM6856_BPCM_CTRL);
	ret = bcm6856_bpcm_early_wait(bpcm);
	if (ret)
		return ret;
	*out = readl_relaxed(bpcm + BCM6856_BPCM_READ_DATA);
	return 0;
}

static int bcm6856_bpcm_early_write(void __iomem *bpcm, u32 dev,
				    u32 word, u32 value)
{
	u32 cfg = readl_relaxed(bpcm + BCM6856_BPCM_CFG);
	u32 req = ((cfg >> 20) & 0x3ffU) * (dev & 0xffU);

	req |= 0x81000000U | (((dev >> 12) & 3U) << 20) | (word & 0xfffffffU);
	writel_relaxed(value, bpcm + BCM6856_BPCM_DATA);
	writel_relaxed(req, bpcm + BCM6856_BPCM_CTRL);
	return bcm6856_bpcm_early_wait(bpcm);
}

static int __init bcm6856_usb30_bpcm_power_on(void)
{
	struct device_node *np;
	void __iomem *bpcm;
	u32 caps = 0, val, word;
	int z, nzones, i, ret = 0;

	/* Strictly guard against running on BCM6858 (Sony NSD-G3000T) multi-SoC kernels! */
	if (!of_machine_is_compatible("brcm,bcm6856"))
		return 0;

	np = of_find_compatible_node(NULL, NULL, "brcm,bcm4908-usb-phy");
	if (!np || !of_device_is_available(np)) {
		of_node_put(np);
		return 0;
	}
	of_node_put(np);

	bpcm = ioremap(BCM6856_PHYS_BPCM, BCM6856_SIZE_BPCM);
	if (!bpcm)
		return 0;

	if (bcm6856_bpcm_early_read(bpcm, BCM6856_BPCM_DEV_USB30, 0x01U,
				    &caps)) {
		ret = -EIO;
		goto out;
	}
	nzones = caps & 0xffU;
	if (nzones > 16)
		nzones = 16;

	for (z = 0; z < nzones; z++) {
		word = BCM6856_BPCM_ZONE_CTRL_WORD(z);
		if (bcm6856_bpcm_early_read(bpcm, BCM6856_BPCM_DEV_USB30,
					    word, &val)) {
			ret = -EIO;
			break;
		}
		if (val & BCM6856_BPCM_ZONE_PWR_ON_STATE)
			continue;
		val = (val & ~BCM6856_BPCM_ZONE_PWR_CTRL_MASK) |
		      BCM6856_BPCM_ZONE_PWR_ON_BITS;
		if (bcm6856_bpcm_early_write(bpcm, BCM6856_BPCM_DEV_USB30,
					     word, val)) {
			ret = -EIO;
			break;
		}
		for (i = 0; i < 100; i++) {
			if (!bcm6856_bpcm_early_read(bpcm,
						     BCM6856_BPCM_DEV_USB30,
						     word, &val) &&
			    (val & BCM6856_BPCM_ZONE_PWR_ON_STATE))
				break;
			udelay(50);
		}
	}

	pr_info("bcm6856: BPCM usb30 power-on %s (%d zone%s)\n",
		ret ? "failed" : "ok", nzones, nzones == 1 ? "" : "s");

	if (!ret && (of_machine_is_compatible("fiberhome,hg5382a3") ||
		     of_machine_is_compatible("fh,hg5382a3"))) {
		void __iomem *gpio, *ctrl;
		static const u32 usb_pwr_pins[] = { 76U, 77U, 78U, 79U };
		u32 v;

		/* HG5382A3 OEM pinctrl: GPIO 76/77 usb0_pwr & 78/79 usb1_pwr -> func 1 */
		gpio = ioremap(BCM6856_PHYS_GPIO, BCM6856_SIZE_GPIO);
		if (gpio) {
			for (i = 0; i < ARRAY_SIZE(usb_pwr_pins); i++) {
				writel_relaxed(0, gpio + BCM6856_PINMUX_TEST);
				writel_relaxed((usb_pwr_pins[i] & 0xfffU) |
					       (1U << 12),
					       gpio + BCM6856_PINMUX_DATA);
				writel_relaxed(BCM6856_PINMUX_LOAD_CMD,
					       gpio + BCM6856_PINMUX_CTRL);
				(void)readl_relaxed(gpio + BCM6856_PINMUX_CTRL);
			}
			iounmap(gpio);
		}

		/* HG5382A3 USB OC pins assert false over-current without OC disable */
		ctrl = ioremap(BCM6856_PHYS_USB_CTRL, BCM6856_SIZE_USB_CTRL);
		if (ctrl) {
			v = readl_relaxed(ctrl + BCM6856_USB_CTRL_SETUP);
			writel_relaxed(v | BCM6856_USB_CTRL_SETUP_OC_DISABLE,
				       ctrl + BCM6856_USB_CTRL_SETUP);
			(void)readl_relaxed(ctrl + BCM6856_USB_CTRL_SETUP);
			iounmap(ctrl);
		}
		pr_info("bcm6856: HG5382A3 USB power pinmux + OC-disable configured\n");
	}
out:
	iounmap(bpcm);
	return 0;
}
subsys_initcall(bcm6856_usb30_bpcm_power_on);

/* ------------------------------------------------------------------
 * Pinmux & optional direct GPIO 23 reset helper
 * ------------------------------------------------------------------ */

static void bcm6856_set_pinmux_locked(struct bcm6856_xrdp_priv *priv,
				      u32 pin, u32 func)
{
	writel_relaxed(0, priv->gpio + BCM6856_PINMUX_TEST);
	writel_relaxed((pin & 0xfffU) | ((func & 0xfU) << 12),
		       priv->gpio + BCM6856_PINMUX_DATA);
	writel_relaxed(BCM6856_PINMUX_LOAD_CMD,
		       priv->gpio + BCM6856_PINMUX_CTRL);
	/* Readback ensures load command completes on the peripheral bus. */
	(void)readl_relaxed(priv->gpio + BCM6856_PINMUX_CTRL);
}

static void bcm6856_set_pinmux(struct bcm6856_xrdp_priv *priv,
			       unsigned int pin, unsigned int func)
{
	unsigned long flags;

	if (!priv->gpio)
		return;

	spin_lock_irqsave(&bcm6856_xrdp_reg_lock, flags);
	bcm6856_set_pinmux_locked(priv, pin, func);
	spin_unlock_irqrestore(&bcm6856_xrdp_reg_lock, flags);
}

static int bcm6856_do_set_pinmux(u32 pin, u32 func)
{
	struct bcm6856_xrdp_priv *priv;
	unsigned long flags;

	if (pin > 0xfffU || func > 0xfU)
		return -EINVAL;

	spin_lock_irqsave(&bcm6856_xrdp_reg_lock, flags);
	priv = g_bcm6856_xrdp_reg_priv;
	if (!priv || !priv->gpio) {
		spin_unlock_irqrestore(&bcm6856_xrdp_reg_lock, flags);
		return -ENODEV;
	}
	bcm6856_set_pinmux_locked(priv, pin, func);
	spin_unlock_irqrestore(&bcm6856_xrdp_reg_lock, flags);
	return 0;
}

static void bcm6856_pinmux_init(struct bcm6856_xrdp_priv *priv)
{
	u32 *pins = NULL;
	int i, count;

	if (!priv->gpio) {
		priv->gpio = devm_ioremap(priv->dev, BCM6856_PHYS_GPIO,
					  BCM6856_SIZE_GPIO);
		if (!priv->gpio) {
			dev_warn(priv->dev,
				 "unable to map GPIO/pinmux at 0x%lx\n",
				 BCM6856_PHYS_GPIO);
			return;
		}
	}

	/* I2C0: SDA=GPIO 19 (0x13), SCL=GPIO 20 (0x14) -> func 1 */
	bcm6856_set_pinmux(priv, BCM6856_PIN_I2C0_SDA,
			   BCM6856_PINMUX_FUNC_I2C0);
	bcm6856_set_pinmux(priv, BCM6856_PIN_I2C0_SCL,
			   BCM6856_PINMUX_FUNC_I2C0);

	/* MDIO5: MDC=GPIO 60 (0x3c), MDIO=GPIO 61 (0x3d) -> func 3 */
	bcm6856_set_pinmux(priv, BCM6856_PIN_MDIO5_MDC,
			   BCM6856_PINMUX_FUNC_MDIO5);
	bcm6856_set_pinmux(priv, BCM6856_PIN_MDIO5_MDIO,
			   BCM6856_PINMUX_FUNC_MDIO5);

	/* Board-specific GPIO pins -> func 4 (DT "brcm,gpio-pins", fallback TEWA-1108V) */
	count = of_property_count_u32_elems(priv->dev->of_node, "brcm,gpio-pins");
	if (count > 0) {
		pins = devm_kcalloc(priv->dev, count, sizeof(*pins), GFP_KERNEL);
		if (!pins)
			return;
		if (of_property_read_u32_array(priv->dev->of_node,
					       "brcm,gpio-pins", pins,
					       count)) {
			devm_kfree(priv->dev, pins);
			pins = NULL;
			count = 0;
		}
	}
	if (count > 0) {
		for (i = 0; i < count; i++)
			bcm6856_set_pinmux(priv, pins[i],
					   BCM6856_PINMUX_FUNC_GPIO);
		devm_kfree(priv->dev, pins);
		pins = NULL;
	} else {
		for (i = 0; i < ARRAY_SIZE(bcm6856_default_gpio_pins); i++)
			bcm6856_set_pinmux(priv,
					   bcm6856_default_gpio_pins[i],
					   BCM6856_PINMUX_FUNC_GPIO);
	}

	/* Optional BCA parallel-LED pins -> func 2 (DT "brcm,per-led-pins") */
	count = of_property_count_u32_elems(priv->dev->of_node,
					    "brcm,per-led-pins");
	if (count > 0) {
		pins = devm_kcalloc(priv->dev, count, sizeof(*pins), GFP_KERNEL);
		if (!pins)
			return;
		if (!of_property_read_u32_array(priv->dev->of_node,
						"brcm,per-led-pins", pins,
						count)) {
			for (i = 0; i < count; i++)
				bcm6856_set_pinmux(priv, pins[i],
						   BCM6856_PINMUX_FUNC_PER_LED);
		}
		devm_kfree(priv->dev, pins);
	}
}

static bool bcm6856_yt8821_dt_has_reset_gpio(struct device_node *mdio_np)
{
	struct device_node *child;
	u32 addr;

	if (!mdio_np)
		return false;

	for_each_available_child_of_node(mdio_np, child) {
		if (!of_property_read_u32(child, "reg", &addr) &&
		    addr == BCM6856_YT8821_MDIO_ADDR &&
		    of_property_present(child, "reset-gpios")) {
			of_node_put(child);
			return true;
		}
	}
	return false;
}

static void bcm6856_yt8821_mmio_reset(struct bcm6856_xrdp_priv *priv)
{
	u32 bit = BIT(BCM6856_YT8821_RESET_GPIO);
	u32 val;

	if (!priv->gpio)
		return;

	/* Drive active-low GPIO 23 LOW for 100 ms, then HIGH for 200 ms (YT8821C & RTL8221B). */
	val = readl_relaxed(priv->gpio + BCM6856_GPIO_DATA(0));
	writel_relaxed(val & ~bit, priv->gpio + BCM6856_GPIO_DATA(0));
	val = readl_relaxed(priv->gpio + BCM6856_GPIO_DIR(0));
	writel_relaxed(val | bit, priv->gpio + BCM6856_GPIO_DIR(0));
	msleep(100);

	val = readl_relaxed(priv->gpio + BCM6856_GPIO_DATA(0));
	writel_relaxed(val | bit, priv->gpio + BCM6856_GPIO_DATA(0));
	msleep(200);
}

/* ------------------------------------------------------------------
 * Internal QEGPHY power-up & AFE RDB tuning (ports 0..2, MDIO 1..3)
 * ------------------------------------------------------------------ */

static void bcm6856_qegphy_power_init(struct bcm6856_xrdp_priv *priv)
{
	void __iomem *reg = priv->xrdp + BCM6856_XRDP_QEGPHY_CTRL;
	u32 v = readl_relaxed(reg);

	v |= BIT(8);				/* PHY_RESET */
	writel_relaxed(v, reg);
	usleep_range(1000, 1500);

	v |= BIT(21);				/* PLL_CLK125_250_SEL = 250MHz */
	writel_relaxed(v, reg);
	usleep_range(1000, 1500);

	v &= ~(BIT(0) | BIT(6));		/* clear IDDQ_BIAS/GLOBAL_PWR */
	writel_relaxed(v, reg);
	usleep_range(1000, 1500);

	v &= ~0x1eU;
	v |= ((~0x7U) & 0xfU) << 1;		/* EXT_PWR_DOWN = ~port_map */
	writel_relaxed(v, reg);
	usleep_range(1000, 1500);

	v &= ~BIT(21);				/* 125MHz */
	writel_relaxed(v, reg);
	usleep_range(1000, 1500);

	v &= ~BIT(8);				/* release reset */
	writel_relaxed(v, reg);
	usleep_range(1000, 1500);
}

static int bcm6856_egphy_rdb_write(struct bcm6856_mdio5 *mdio, u32 phy,
				   u16 reg, u16 val)
{
	int ret;

	ret = bcm6856_mdio5_write_c22(mdio, phy, 0x17, 0x0f7e);
	if (!ret)
		ret = bcm6856_mdio5_write_c22(mdio, phy, 0x15, 0x0000);
	if (!ret)
		ret = bcm6856_mdio5_write_c22(mdio, phy, 0x1e, reg);
	if (!ret)
		ret = bcm6856_mdio5_write_c22(mdio, phy, 0x1f, val);
	if (!ret)
		ret = bcm6856_mdio5_write_c22(mdio, phy, 0x1e, 0x87);
	if (!ret)
		ret = bcm6856_mdio5_write_c22(mdio, phy, 0x1f, 0x8000);
	return ret;
}

static int bcm6856_egphy_init(struct bcm6856_xrdp_priv *priv, u32 phy)
{
	static const u16 seq[][2] = {
		{ 0x028, 0x0c30 }, { 0x1e5, 0x0000 }, { 0x1ea, 0x0bcc },
		{ 0x1e4, 0x233f }, { 0x1ec, 0xad40 }, { 0x125, 0x091b },
		{ 0x152, 0x87f6 }, { 0x156, 0x017d }, { 0x166, 0x0015 },
		{ 0x0b0, 0x0010 }, { 0x0b0, 0x0000 },
	};
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(seq); i++) {
		ret = bcm6856_egphy_rdb_write(&priv->mdio, phy,
					      seq[i][0], seq[i][1]);
		if (ret) {
			dev_warn(priv->dev,
				 "EGPHY%u RDB reg 0x%03x failed: %d\n",
				 phy, seq[i][0], ret);
			return ret;
		}
	}

	return bcm6856_mdio5_write_c22(&priv->mdio, phy, MII_BMCR, 0x1340);
}

/* ------------------------------------------------------------------
 * UNIMAC helpers (ports 0, 1, 2, 5)
 * ------------------------------------------------------------------ */

static void bcm6856_write_smac_slot_locked(struct bcm6856_xrdp_priv *priv,
					   u8 slot, const u8 *mac)
{
	void __iomem *dst;
	u32 w0, w1;

	if (slot >= BCM6856_BBH_SMAC_SLOTS || !priv->bbh)
		return;
	memcpy(priv->smac_tbl[slot], mac, ETH_ALEN);
	priv->smac_valid_mask |= BIT(slot);

	dst = priv->bbh + BCM6856_BBH_PORT_SMAC_TBL + (u32)slot * 8U;
	w0 = ((u32)mac[0] << 24) | ((u32)mac[1] << 16) |
	     ((u32)mac[2] << 8) | (u32)mac[3];
	w1 = ((u32)mac[4] << 24) | ((u32)mac[5] << 16);
	bcm6856_be32_write(w0, dst);
	bcm6856_be32_write(w1, dst + 4);
	wmb();
}

static void bcm6856_unimac_set_mac(struct bcm6856_xrdp_priv *priv, u32 port,
				   const u8 *addr)
{
	if (port < BCM6856_MAX_LAN_PORTS) {
		void __iomem *conf = bcm6856_umac_conf(priv, port);
		u32 lo = (u32)addr[0] | ((u32)addr[1] << 8) |
			 ((u32)addr[2] << 16) | ((u32)addr[3] << 24);
		u32 hi = (u32)addr[4] | ((u32)addr[5] << 8);

		writel_relaxed(lo, conf + BCM6856_UMAC_MAC0);
		writel_relaxed(hi, conf + BCM6856_UMAC_MAC1);
		wmb();
	}

	if (port < BCM6856_MAX_PORTS) {
		spin_lock_bh(&priv->hw_lock);
		bcm6856_write_smac_slot_locked(priv, (u8)port, addr);
		spin_unlock_bh(&priv->hw_lock);
	}
}

static void bcm6856_unimac_init(struct bcm6856_xrdp_priv *priv, u32 port)
{
	void __iomem *conf;
	void __iomem *top;
	u32 v;

	if (port >= BCM6856_MAX_LAN_PORTS)
		return;

	conf = bcm6856_umac_conf(priv, port);
	top = bcm6856_umac_top(priv, port);

	v = readl_relaxed(conf + BCM6856_UMAC_CMD);
	v = (v & BCM6856_UMAC_CMD_INIT_KEEP) | BCM6856_UMAC_CMD_INIT_SET;
	v &= ~(BCM6856_UMAC_CMD_TX_ENA | BCM6856_UMAC_CMD_RX_ENA);
	writel_relaxed(v, conf + BCM6856_UMAC_CMD);

	writel_relaxed(0xffffU, conf + BCM6856_UMAC_FRM_LEN);

	v = readl_relaxed(top + BCM6856_UMAC_TOP_CTRL);
	writel_relaxed(v | BCM6856_UMAC_TOP_GMII_DIRECT,
		       top + BCM6856_UMAC_TOP_CTRL);

	v = readl_relaxed(top + BCM6856_UMAC_TOP_RX_MAX_PKT);
	writel_relaxed((v & ~0x3fffU) | BCM6856_UMAC_MAX_PKT_VLAN,
		       top + BCM6856_UMAC_TOP_RX_MAX_PKT);

	v = readl_relaxed(conf + BCM6856_UMAC_RX_MAX_PKT_SIZE);
	writel_relaxed((v & ~0x3fffU) | BCM6856_UMAC_MAX_PKT_VLAN,
		       conf + BCM6856_UMAC_RX_MAX_PKT_SIZE);
	wmb();
}

static void bcm6856_unimac_set_enable(struct bcm6856_xrdp_priv *priv, u32 port,
				      bool enable)
{
	void __iomem *conf;
	u32 v;

	if (port >= BCM6856_MAX_LAN_PORTS)
		return;

	conf = bcm6856_umac_conf(priv, port);
	v = readl_relaxed(conf + BCM6856_UMAC_CMD);

	if (enable)
		v |= BCM6856_UMAC_CMD_TX_ENA | BCM6856_UMAC_CMD_RX_ENA;
	else
		v &= ~(BCM6856_UMAC_CMD_TX_ENA | BCM6856_UMAC_CMD_RX_ENA);
	writel_relaxed(v, conf + BCM6856_UMAC_CMD);
	wmb();
}

static void bcm6856_unimac_config_link(struct bcm6856_xrdp_priv *priv,
				       u32 port, int speed, int duplex)
{
	void __iomem *conf;
	u32 ipg_val, sp_val, ipg, cmd;

	if (port >= BCM6856_MAX_LAN_PORTS)
		return;

	conf = bcm6856_umac_conf(priv, port);

	switch (speed) {
	case SPEED_2500:
		sp_val = BCM6856_UMAC_CMD_SPEED_2500;
		ipg_val = BCM6856_UMAC_IPG_1G_2P5G;
		break;
	case SPEED_1000:
		sp_val = BCM6856_UMAC_CMD_SPEED_1000;
		ipg_val = BCM6856_UMAC_IPG_1G_2P5G;
		break;
	case SPEED_100:
		sp_val = BCM6856_UMAC_CMD_SPEED_100;
		ipg_val = BCM6856_UMAC_IPG_10_100;
		break;
	default:
		sp_val = BCM6856_UMAC_CMD_SPEED_10;
		ipg_val = BCM6856_UMAC_IPG_10_100;
		break;
	}

	/* Hold UNIMAC in SW_RESET while changing speed/duplex/IPG (matches stock mac_hwapi_set_configuration) */
	cmd = readl_relaxed(conf + BCM6856_UMAC_CMD);
	cmd |= BCM6856_UMAC_CMD_SW_RESET;
	writel_relaxed(cmd, conf + BCM6856_UMAC_CMD);
	wmb();

	/* HD_BKP_CNTL (+0x04): ipg_config_rx is bits [6:2]; keep hd_fc_ena (bit 0) cleared */
	ipg = readl_relaxed(conf + BCM6856_UMAC_HD_BKP_CNTL);
	ipg &= ~(BCM6856_UMAC_IPG_MASK | BCM6856_UMAC_HD_FC_ENA);
	ipg |= (ipg_val << BCM6856_UMAC_IPG_SHIFT) & BCM6856_UMAC_IPG_MASK;
	writel_relaxed(ipg, conf + BCM6856_UMAC_HD_BKP_CNTL);

	cmd &= ~BCM6856_UMAC_CMD_SPEED_MASK;
	cmd |= (sp_val << BCM6856_UMAC_CMD_SPEED_SHIFT);
	if (duplex == DUPLEX_FULL)
		cmd &= ~BCM6856_UMAC_CMD_HD_ENA;
	else
		cmd |= BCM6856_UMAC_CMD_HD_ENA;
	cmd |= BCM6856_UMAC_CMD_RX_PAUSE_IGN | BCM6856_UMAC_CMD_TX_PAUSE_IGN;
	cmd |= BCM6856_UMAC_CMD_TX_ENA | BCM6856_UMAC_CMD_RX_ENA;
	writel_relaxed(cmd, conf + BCM6856_UMAC_CMD);
	wmb();

	if (speed == SPEED_10)
		udelay(1000);

	cmd &= ~BCM6856_UMAC_CMD_SW_RESET;
	writel_relaxed(cmd, conf + BCM6856_UMAC_CMD);
	wmb();
}

static inline void bcm6856_fpm_free_token(struct bcm6856_xrdp_priv *priv,
					  u32 fpm_idx, u32 len)
{
	writel_relaxed(BIT(31) | ((fpm_idx & 0xffffU) << 12) | (len & 0xfffU),
		       priv->fpm + BCM6856_FPM_ALLOC_POOL2);
	wmb();
}

/* ------------------------------------------------------------------
 * Optional pure-source Runner Core 0 firmware loader
 * ------------------------------------------------------------------ */

int bcm6856_xrdp_load_rnr_fw_name(struct bcm6856_xrdp_priv *priv,
				  const char *fw_name, bool fastpath)
{
	void __iomem *rnr0 = priv->xrdp + BCM6856_XRDP_RNR_REGS;
	void __iomem *inst = priv->bbh + BCM6856_RNR_INST0_OFF;
	void __iomem *cntxt = priv->bbh + BCM6856_RNR_CNTXT0_OFF;
	const struct firmware *fw = NULL;
	u32 ctrl, words, i;
	bool need_napi_resume = false;
	int ret;

	ret = request_firmware(&fw, fw_name, priv->dev);
	if (ret) {
		dev_err(priv->dev,
			"unable to load pure-source Runner firmware '%s' (%d)\n",
			fw_name, ret);
		return ret;
	}

	if (fw->size < 4 || fw->size > BCM6856_RNR_INST_WORDS * 4U ||
	    (fw->size % 4U) != 0) {
		dev_err(priv->dev,
			"invalid Runner firmware '%s' size %zu (expected 4..%u, 4B aligned)\n",
			fw_name, fw->size,
			BCM6856_RNR_INST_WORDS * 4U);
		release_firmware(fw);
		return -EINVAL;
	}

	words = (u32)(fw->size / 4U);

	mutex_lock(&priv->state_lock);
	if (READ_ONCE(priv->stopping)) {
		mutex_unlock(&priv->state_lock);
		release_firmware(fw);
		return -ENODEV;
	}

	/*
	 * Refuse reloading fastpath Core 0 FW while multi-core workers are live so
	 * TAP_C3_TAIL..TAP_C7_TAIL and Core 1 queues cannot desync running cores.
	 */
	if (fastpath &&
	    (READ_ONCE(priv->fp_dispatch_mask) != 0U ||
	     READ_ONCE(priv->rx_c3_active) ||
	     READ_ONCE(priv->rx_c7_active) ||
	     READ_ONCE(priv->tx_core1_active))) {
		mutex_unlock(&priv->state_lock);
		release_firmware(fw);
		dev_warn(priv->dev,
			 "refusing fastpath FW reload while workers are live (mask=0x%x c1=%d c3=%d c7=%d)\n",
			 priv->fp_dispatch_mask, priv->tx_core1_active ? 1 : 0,
			 priv->rx_c3_active ? 1 : 0, priv->rx_c7_active ? 1 : 0);
		return -EBUSY;
	}

	/*
	 * Switching back to host-bridge FW: safely detach Core 1/3/7 handles
	 * BEFORE halting Core 0 so Linux resumes Core 0 legacy RX/TX cleanly.
	 */
	if (!fastpath &&
	    (priv->fp_dispatch_mask != 0U || priv->rx_c3_active ||
	     priv->rx_c7_active || priv->tx_core1_active)) {
		unsigned long ier_flags;

		spin_lock_bh(&priv->hw_lock);
		priv->fp_dispatch_mask = 0U;
		bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_FP_DISPATCH_MASK);
		wmb();
		spin_unlock_bh(&priv->hw_lock);

		spin_lock_bh(&priv->tx_lock);
		WRITE_ONCE(priv->tx_core1_active, false);
		priv->tx_c1_mem = NULL;
		priv->tx_c1_wakeup = NULL;
		priv->tx_doorbell_pending = 0;
		spin_unlock_bh(&priv->tx_lock);

		spin_lock_irqsave(&priv->ier_lock, ier_flags);
		WRITE_ONCE(priv->rx_c3_active, false);
		WRITE_ONCE(priv->rx_c7_active, false);
		priv->ier_mask &= ~(BIT(0) | BIT(1));
		writel_relaxed(priv->ier_mask,
			       priv->xrdp + BCM6856_XRDP_UBUS_SLV_IER);
		wmb();
		spin_unlock_irqrestore(&priv->ier_lock, ier_flags);

		if (priv->rx_irq > 0)
			synchronize_irq(priv->rx_irq);
		if (priv->rx_irq1 > 0)
			synchronize_irq(priv->rx_irq1);
		if (priv->rx_running) {
			if (priv->napi_dev)
				napi_disable(&priv->rx_napi);
			if (priv->napi_dev1)
				napi_disable(&priv->rx_napi1);
			hrtimer_cancel(&priv->rx_timer);
			need_napi_resume = true;
		}

		spin_lock_bh(&priv->hw_lock);
		priv->rx_c3_mem = NULL;
		priv->rx_c3_dma_dev = NULL;
		priv->rx_c3_ddr_va = NULL;
		priv->rx_c3_ddr_pa = 0;
		priv->rx_c7_mem = NULL;
		priv->rx_c7_dma_dev = NULL;
		priv->rx_c7_ddr_va = NULL;
		priv->rx_c7_ddr_pa = 0;
		spin_unlock_bh(&priv->hw_lock);
	}

	spin_lock_bh(&priv->hw_lock);
	spin_lock(&priv->tx_lock);

	/* Mask UBUS_SLV RX IRQs (Q0 BIT(0) & Q1 BIT(1)) while reloading Core 0 */
	{
		unsigned long ier_flags;

		spin_lock_irqsave(&priv->ier_lock, ier_flags);
		priv->ier_mask = 0U;
		writel_relaxed(0U, priv->xrdp + BCM6856_XRDP_UBUS_SLV_IER);
		wmb();
		spin_unlock_irqrestore(&priv->ier_lock, ier_flags);
	}
	writel_relaxed(BIT(0) | BIT(1), priv->xrdp + BCM6856_XRDP_UBUS_SLV_ISR);
	wmb();

	/* Wait for any active Host TX ring entries to drain so Thr 1 sleeps cleanly */
	if (priv->tx_ring_active) {
		u32 wait_us;

		if (priv->tx_doorbell_pending) {
			wmb();
			writel_relaxed(1, priv->xrdp + BCM6856_XRDP_QM_DOORBELL);
			priv->tx_doorbell_pending = 0;
		}
		for (wait_us = 0; wait_us < 5000; wait_us += 10) {
			u32 busy = 0;

			for (i = 0; i < BCM6856_BBH_HOST_TX_ENTRIES; i++) {
				if (bcm6856_be32_read(priv->bbh +
						      BCM6856_BBH_HOST_TX_RING +
						      (i << 4)) != 0) {
					busy = 1;
					break;
				}
			}
			if (!busy)
				break;
			udelay(10);
		}
		udelay(50);
	}

	/* Halt Core 0 cleanly before updating instruction/context RAM */
	ctrl = readl_relaxed(rnr0 + BCM6856_RNR_CFG_GLOBAL_CTRL);
	writel_relaxed(ctrl & ~BIT(0), rnr0 + BCM6856_RNR_CFG_GLOBAL_CTRL);
	wmb();
	udelay(50);

	/*
	 * If switching out of an active fastpath firmware, drain any trailing
	 * (<= 6 per port) completed SBPM chains still queued in FP_FREE_RING
	 * so repeated hot-reloads leak zero SBPM buffers.
	 */
	if (priv->rnr_offload_enabled &&
	    bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_INIT_DONE)) {
		u32 p;

		for (p = 0; p < BCM6856_MAX_PORTS; p++) {
			u8 head = readb_relaxed(priv->bbh +
						BCM6856_BBH_FP_FREE_HEAD + p);
			u8 tail = readb_relaxed(priv->bbh +
						BCM6856_BBH_FP_FREE_TAIL + p);
			u32 n = 0;

			while (head != tail && n < BCM6856_BBH_FP_FREE_SLOTS) {
				u32 off = BCM6856_BBH_FP_FREE_RING + (p << 5) +
					  ((u32)(head & 7U) << 2);
				u32 entry = bcm6856_be32_read(priv->bbh + off);
				u16 bn0 = entry & BCM6856_SBPM_BN_MASK;

				if (bn0 < BCM6856_SBPM_NULL)
					bcm6856_sbpm_free(priv, bn0);
				head++;
				n++;
			}
		}
	}

	/* Ensure Core 0 PSRAM DMA window config matches silicon-proven 0x826 */
	writel_relaxed(0x00000826U, rnr0 + BCM6856_RNR_CFG_PSRAM_CFG);

	/* Write BE32 instructions to RNR_INST[0] (0x82c10000); pad rest with NOP */
	for (i = 0; i < words; i++)
		bcm6856_be32_write(get_unaligned_be32(fw->data + i * 4U),
				   inst + i * 4U);
	for (; i < BCM6856_RNR_INST_WORDS; i++)
		bcm6856_be32_write(BCM6856_RNR_NOP, inst + i * 4U);

	/* Zero RNR_CNTXT[0] (0x82c18000, 16 threads x 96 B = r8..r31) */
	for (i = 0; i < (BCM6856_RNR_CNTXT_THREADS * BCM6856_RNR_CNTXT_STRIDE); i += 4U)
		writel_relaxed(0, cntxt + i);

	/* Initialize Thread 0 (RX) context (BE32 registers, 16x96B layout) */
	bcm6856_be32_write((rnr_rx_flow << 16) | 0U,
			   priv->bbh + BCM6856_RNR_CNTXT_REG(0, 9));
	bcm6856_be32_write(BCM6856_BBH_RX_HDR_OFF,
			   priv->bbh + BCM6856_RNR_CNTXT_REG(0, 10));
	bcm6856_be32_write((0x0154U << 16) | 0x0140U,
			   priv->bbh + BCM6856_RNR_CNTXT_REG(0, 16));
	bcm6856_be32_write(BCM6856_BBH_RX_RING,
			   priv->bbh + BCM6856_RNR_CNTXT_REG(0, 17));

	/* Initialize Thread 1 (TX) context */
	bcm6856_be32_write(BCM6856_BBH_TX_HDR,
			   priv->bbh + BCM6856_RNR_CNTXT_REG(1, 8));
	bcm6856_be32_write(BCM6856_BBH_TX_EGRESS,
			   priv->bbh + BCM6856_RNR_CNTXT_REG(1, 9));
	bcm6856_be32_write(0x0308U << 16,
			   priv->bbh + BCM6856_RNR_CNTXT_REG(1, 16));

	/* Flush any pending RX ring descriptors & free their SBPM chains */
	bcm6856_bbh_rx_flush(priv);

	/* Reclaim any stranded FPM/SBPM descriptors before zeroing 64-slot Host TX ring */
	for (i = 0; i < BCM6856_BBH_HOST_TX_ENTRIES; i++) {
		void __iomem *e = priv->bbh + BCM6856_BBH_HOST_TX_RING + i * 16U;
		u32 w1 = bcm6856_be32_read(e + 0x00);

		if (priv->tx_ring_active && w1 != 0U) {
			u32 w3 = bcm6856_be32_read(e + 0x0c);

			if (w3 & BIT(30)) {
				u16 bn0 = w3 & BCM6856_SBPM_BN_MASK;

				if (bn0 < BCM6856_SBPM_NULL)
					bcm6856_sbpm_free(priv, bn0);
			} else if (priv->fpm_tx_ready && priv->fpm) {
				u32 len = w1 & 0x3fffU;

				bcm6856_fpm_free_token(priv, w3 & 0xffffU,
						       len ? len : 64U);
			}
		}
		writel_relaxed(0, e + 0x00);
		writel_relaxed(0, e + 0x04);
		writel_relaxed(0, e + 0x08);
		writel_relaxed(0, e + 0x0c);
	}
	/* Keep Core 0 FP_TXQ_TAIL synced with Core 1 mirrored FP_TXQ_HEAD across FW reloads */
	if (priv->fp_dispatch_mask & BIT(1)) {
		for (i = 0; i < 8U; i += 4U)
			writel_relaxed(readl_relaxed(priv->bbh + 0x1110U + i),
				       priv->bbh + 0x1118U + i);
	} else {
		for (i = 0x1110U; i < 0x1120U; i += 4U)
			writel_relaxed(0U, priv->bbh + i);
	}
	bcm6856_be32_write(1U, priv->bbh + BCM6856_BBH_RX_IRQ_ITR_VAL);
	bcm6856_be32_write(2U, priv->bbh + BCM6856_BBH_RX_IRQ1_ITR_VAL);
	bcm6856_be32_write(priv->fp_dispatch_mask,
			   priv->bbh + BCM6856_BBH_FP_DISPATCH_MASK);
	bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_TAP_C3_TAIL);
	bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_TAP_C4_TAIL);
	bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_TAP_C5_TAIL);
	bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_TAP_C6_TAIL);
	bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_TAP_C7_TAIL);
	bcm6856_be32_write(priv->rx_irq > 0 ? 1U : 0U,
			   priv->bbh + BCM6856_BBH_RX_IRQ_ENABLE);
	bcm6856_be32_write(1U, priv->bbh + BCM6856_BBH_TX_RING_MODE);
	bcm6856_be32_write(BCM6856_BBH_HOST_TX_RING,
			   priv->bbh + BCM6856_BBH_TX_RING_CONS);
	priv->tx_ring_prod = 0;
	priv->tx_ring_active = true;
	WRITE_ONCE(priv->use_rx_irq, priv->rx_irq > 0);

	/* Reset fastpath TX counters, stats, and init/enable/policy flags in RNR_MEM[0] */
	for (i = 0; i < 8U; i++)
		writeb_relaxed(0, priv->bbh + BCM6856_BBH_FP_TX_CNT + i);
	bcm6856_be32_write(priv->fp_policy_flags,
			   priv->bbh + BCM6856_BBH_FP_POLICY_FLAGS);
	bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_FP_STAT_V6_HITS);
	bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_FP_STAT_V6_MISS);
	bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_FP_STAT_FAKEIP);
	bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_FP_STAT_QUIC_DROP);
	bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_FP_STAT_VLAN);
	bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_FP_STAT_PPPOE);
	bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_FP_INIT_DONE);
	bcm6856_be32_write(fastpath ? 1U : 0U, priv->bbh + BCM6856_BBH_FP_ENABLE);
	bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_FP_STAT_HITS);
	bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_FP_STAT_MISS);
	bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_FP_STAT_NONIP);
	bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_FP_STAT_TXFULL);
	for (i = BCM6856_BBH_FP_TCAM_VERDICT_W2;
	     i < BCM6856_BBH_FP_TCAM_RULE_HITS + BCM6856_TCAM_RULE_HIT_SLOTS * 4U;
	     i += 4U)
		writel_relaxed(0U, priv->bbh + i);

	/* Re-populate egress SMAC table in RNR_MEM[0x0240] and ENCAP table in [0x0080] */
	for (i = 0; i < BCM6856_BBH_SMAC_SLOTS; i++) {
		if (priv->smac_valid_mask & BIT(i))
			bcm6856_write_smac_slot_locked(priv, (u8)i,
						       priv->smac_tbl[i]);
	}
	for (i = 0; i < BCM6856_BBH_ENCAP_SLOTS; i++) {
		if (priv->encap_valid_mask & BIT(i))
			bcm6856_be32_write(priv->encap_tbl[i],
					   priv->bbh + BCM6856_BBH_ENCAP_TBL +
					   i * 4U);
	}
	priv->tx_doorbell_pending = 0;

	/* Sync host TX sequence counters before restarting Core 0 */
	for (i = 0; i < BCM6856_MAX_LAN_PORTS; i++) {
		priv->tx_seq[i] = readb_relaxed(priv->bbh + BCM6856_BBH_TX_SEQ + i);
		writeb_relaxed(priv->tx_seq[i], priv->bbh + BCM6856_BBH_HOST_TX_CNT + i);
	}
	if (priv->pon_configured) {
		for (i = 0; i < BCM6856_PON_MAX_TCONTS; i++) {
			u8 hw = readb_relaxed(priv->bbh + BCM6856_BBH_WAN_TX_SEQ + i);

			writeb_relaxed(hw, priv->bbh + BCM6856_BBH_WAN_HOST_TX_CNT + i);
			writeb_relaxed(0, priv->bbh + BCM6856_BBH_WAN_FP_TX_CNT + i);
		}
		priv->tx_seq[BCM6856_PORT_PON] =
			readb_relaxed(priv->bbh + BCM6856_BBH_WAN_TX_SEQ +
				      priv->pon_def_tcont);
		writeb_relaxed(priv->tx_seq[BCM6856_PORT_PON],
			       priv->bbh + BCM6856_BBH_HOST_TX_CNT +
			       BCM6856_PORT_PON);
		writeb_relaxed(priv->pon_def_flow,
			       priv->bbh + BCM6856_BBH_PON_TX_CFG + 0U);
		writeb_relaxed(priv->pon_def_tcont,
			       priv->bbh + BCM6856_BBH_PON_TX_CFG + 1U);
		writeb_relaxed(priv->pon_omci_flow,
			       priv->bbh + BCM6856_BBH_PON_TX_CFG + 2U);
		writeb_relaxed((u8)priv->pon_mode,
			       priv->bbh + BCM6856_BBH_PON_TX_CFG + 3U);
		writeb_relaxed(priv->pon_omci_tcont,
			       priv->bbh + BCM6856_BBH_PON_TX_CFG + 5U);
		writeb_relaxed(priv->pon_tx_en ? 1U : 0U,
			       priv->bbh + BCM6856_BBH_PON_TX_CFG + 7U);
	} else {
		priv->tx_seq[BCM6856_PORT_PON] = 0;
		writeb_relaxed(0, priv->bbh + BCM6856_BBH_HOST_TX_CNT +
			       BCM6856_PORT_PON);
	}

	/* Initialize global_regs[1] = 1 (BE32) at RNR_MEM[0][0x64] and start Core 0 */
	bcm6856_be32_write(1U, priv->bbh + BCM6856_RNR_MEM0_FLAG);
	wmb();

	writel_relaxed(ctrl | BIT(0), rnr0 + BCM6856_RNR_CFG_GLOBAL_CTRL);
	wmb();

	priv->rx_idx = 0;
	priv->rx_synced = false;
	priv->fw_loaded = true;
	priv->attached_running = false;
	priv->rnr_offload_enabled = fastpath ? 1U : 0U;
	priv->fw_size = fw->size;
	snprintf(priv->fw_source, sizeof(priv->fw_source), "firmware:%s", fw_name);

	spin_unlock(&priv->tx_lock);
	spin_unlock_bh(&priv->hw_lock);

	if (need_napi_resume) {
		if (priv->napi_dev)
			napi_enable(&priv->rx_napi);
		if (priv->napi_dev1)
			napi_enable(&priv->rx_napi1);
	}
	if (READ_ONCE(priv->rx_running)) {
		unsigned long ier_flags;

		if (READ_ONCE(priv->use_rx_irq)) {
			u32 mask = BIT(0);

			hrtimer_cancel(&priv->rx_timer);
			spin_lock_irqsave(&priv->ier_lock, ier_flags);
			if (READ_ONCE(priv->rx_c7_active) && priv->rx_irq1 > 0)
				mask |= BIT(1);
			writel_relaxed(mask, priv->xrdp + BCM6856_XRDP_UBUS_SLV_ISR);
			wmb();
			priv->ier_mask |= mask;
			writel_relaxed(priv->ier_mask,
				       priv->xrdp + BCM6856_XRDP_UBUS_SLV_IER);
			wmb();
			napi_schedule_irqoff(&priv->rx_napi);
			if (mask & BIT(1))
				napi_schedule_irqoff(&priv->rx_napi1);
			spin_unlock_irqrestore(&priv->ier_lock, ier_flags);
		} else {
			spin_lock_irqsave(&priv->ier_lock, ier_flags);
			hrtimer_start(&priv->rx_timer,
				      ns_to_ktime(priv->poll_interval_ns),
				      HRTIMER_MODE_REL);
			spin_unlock_irqrestore(&priv->ier_lock, ier_flags);
		}
	}
	mutex_unlock(&priv->state_lock);

	dev_info(priv->dev,
		 "loaded pure-source Runner FW '%s' (%u words / %zu bytes, fastpath=%u, rx_irq=%d, tx_ring=64, fpm_tx=%d)\n",
		 fw_name, words, fw->size, priv->rnr_offload_enabled,
		 priv->use_rx_irq ? priv->rx_irq : 0,
		 priv->fpm_tx_ready ? 1 : 0);
	release_firmware(fw);
	return 0;
}

int bcm6856_xrdp_load_rnr_fw(struct bcm6856_xrdp_priv *priv)
{
	return bcm6856_xrdp_load_rnr_fw_name(priv, BCM6856_RNR_FW_NAME, false);
}

/* ------------------------------------------------------------------
 * PHY adjust_link callback
 * ------------------------------------------------------------------ */

static void bcm6856_adjust_link(struct net_device *ndev)
{
	struct bcm6856_port *port = netdev_priv(ndev);
	struct bcm6856_xrdp_priv *priv = port->priv;
	struct phy_device *phydev = port->phydev;
	bool changed = false;

	if (!phydev)
		return;

	if (phydev->link) {
		if (!READ_ONCE(port->link) || port->speed != phydev->speed ||
		    port->duplex != phydev->duplex) {
			changed = true;
			port->speed = phydev->speed;
			port->duplex = phydev->duplex;

			if (port->is_2p5g &&
			    (priv->last_sgmii_speed != phydev->speed ||
			     !priv->sgmii_pll_locked))
				bcm6856_sgmii_set_speed(priv, phydev->speed);

			bcm6856_unimac_config_link(priv, port->port_id,
						   phydev->speed,
						   phydev->duplex);
			smp_wmb();
			WRITE_ONCE(port->link, 1);
		}
	} else if (READ_ONCE(port->link)) {
		changed = true;
		WRITE_ONCE(port->link, 0);
		port->speed = SPEED_UNKNOWN;
		port->duplex = DUPLEX_UNKNOWN;
		bcm6856_unimac_set_enable(priv, port->port_id, false);
	}

	if (changed)
		phy_print_status(phydev);
}

/* ------------------------------------------------------------------
 * Adaptive hrtimer + shared NAPI RX path
 * ------------------------------------------------------------------ */

static struct bcm6856_port *bcm6856_map_src_port(struct bcm6856_xrdp_priv *priv,
						 u32 raw_src, u32 w0, u32 w1)
{
	u32 src_port = raw_src & 0x1fU;

	if (src_port < BCM6856_MAX_PORTS && priv->ports[src_port])
		return priv->ports[src_port];

	if (!priv->unknown_src_logged) {
		priv->unknown_src_logged = true;
		dev_warn(priv->dev,
			 "unmapped BBH RX src_port=%u (raw6=%u w0=0x%08x w1=0x%08x)\n",
			 src_port, raw_src, w0, w1);
	} else {
		dev_warn_ratelimited(priv->dev,
				     "unmapped BBH RX src_port=%u (raw6=%u)\n",
				     src_port, raw_src);
	}

	return NULL;
}

static bool bcm6856_rx_has_pending(struct bcm6856_xrdp_priv *priv)
{
	u32 start = priv->rx_idx & 0xffU;
	int tries, limit = priv->rx_synced ? 1 : BCM6856_BBH_RX_RING_ENTRIES;

	if (READ_ONCE(priv->rx_c3_active)) {
		smp_rmb();
		if (priv->rx_c3_mem) {
			u32 c3_idx = READ_ONCE(priv->rx_c3_cons) & 127U;

			if (bcm6856_be32_read(priv->rx_c3_mem + 0x0800U + (c3_idx << 4) + 0x04U))
				return true;
		}
		return false;
	}
	for (tries = 0; tries < limit; tries++) {
		u32 idx = (start + (u32)tries * 4U) & 0xffU;
		void __iomem *e = priv->bbh + BCM6856_BBH_RX_RING + (idx << 2);

		if (bcm6856_be32_read(e + 0x04))
			return true;
	}
	return false;
}

/*
 * Classify packet into Core 1 native 8-Queue Hybrid SP/WRR scheduler
 * (Q7 highest -> Q0 lowest), 1:1 aligned with 802.1p, Linux tc 8-VoQ,
 * and QoS QUEUE_ROLES / COS_DSCP_MAP ([8, 10, 0, 18, 26, 34, 46, 48]):
 *   Q7: Control / DNS / ICMP / DHCP / SSH   (DSCP CS6=48)
 *   Q6: Games / Voice / Pure TCP ACK        (DSCP EF=46)
 *   Q5: Interactive / Remote / Meetings     (DSCP AF41=34)
 *   Q4: Video / Streaming / Web Fast        (DSCP AF31=26)
 *   Q3: Web Balanced (HTTPS/QUIC 443)       (DSCP AF21=18)
 *   Q2: Default / Normal                    (DSCP BE=0)
 *   Q1: Elephant / CDN Bulk                 (DSCP AF11=10)
 *   Q0: BT / P2P / Scavenger                (DSCP CS1=8)
 */
static u8 bcm6856_classify_tx_queue(const struct sk_buff *skb)
{
	u32 wire_len = skb->len;
	u32 hlen = skb_headlen(skb);
	u8 hdr[96];
	const u8 *data = skb->data;
	u16 et;
	u32 off = ETH_HLEN;
	int vlan_depth;

	/* 1. Post-ingress Netfilter / L7 DPI / Manual QoS CoS mark (highest precedence) */
	if (skb->mark & 0x08000000U)
		return (u8)((skb->mark >> 24) & 7U);

	/* 2. Core 0 hardware TCAM QOS_CLASSIFY / PROXY_BYPASS verdict (0..7) */
	if ((skb->priority & BCM6856_TCAM_SKB_PRIO_MASK) ==
	    BCM6856_TCAM_SKB_PRIO_MAGIC)
		return (u8)(skb->priority & 7U);

	if (unlikely(wire_len < ETH_HLEN))
		return 2;

	/* Nonlinear skb OOB protection: copy up to 96B header into stack buffer */
	if (unlikely(hlen < min_t(u32, wire_len, sizeof(hdr)))) {
		u32 copy_len = min_t(u32, wire_len, sizeof(hdr));

		if (skb_copy_bits(skb, 0, hdr, copy_len))
			return 2;
		data = hdr;
		hlen = copy_len;
	}

	et = get_unaligned_be16(data + 12);
	for (vlan_depth = 0; vlan_depth < 2 &&
	     (et == ETH_P_8021Q || et == ETH_P_8021AD); vlan_depth++) {
		if (hlen < off + 4U)
			return 2;
		off += 4U;
		et = get_unaligned_be16(data + off - 2U);
	}

	if (et == ETH_P_ARP || et == ETH_P_PAE || et == ETH_P_PPP_DISC)
		return 7;

	if (et == ETH_P_PPP_SES && hlen >= off + 8U) {
		if (data[off] == 0x11U && data[off + 1U] == 0x00U) {
			u16 ppp_proto = get_unaligned_be16(data + off + 6U);

			off += 8U;
			if (ppp_proto == 0x0021U)
				et = ETH_P_IP;
			else if (ppp_proto == 0x0057U)
				et = ETH_P_IPV6;
			else if (ppp_proto == 0xc021U || ppp_proto == 0xc023U ||
				 ppp_proto == 0xc223U || ppp_proto == 0x8021U ||
				 ppp_proto == 0x8057U)
				return 7;
			else
				return 2;
		}
	}

	if (et == ETH_P_IP && hlen >= off + 20U && (data[off] >> 4) == 4U) {
		u8 dscp = data[off + 1U] >> 2;
		u8 proto = data[off + 9U];
		u32 ihl = (u32)(data[off] & 0x0fU) * 4U;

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

		if (proto == IPPROTO_ICMP)
			return 7;
		if (ihl >= 20U && ihl <= 60U &&
		    !(get_unaligned_be16(data + off + 6U) & 0x1fffU) &&
		    hlen >= off + ihl + 4U &&
		    (proto == IPPROTO_TCP || proto == IPPROTO_UDP)) {
			u16 sp = get_unaligned_be16(data + off + ihl);
			u16 dp = get_unaligned_be16(data + off + ihl + 2U);

			if (sp == 53U || dp == 53U || sp == 67U || dp == 67U ||
			    sp == 68U || dp == 68U || sp == 22U || dp == 22U)
				return 7;
			if (proto == IPPROTO_TCP && wire_len <= off + 60U)
				return 6;
			if (sp == 443U || dp == 443U)
				return 3;
		}
	} else if (et == ETH_P_IPV6 && hlen >= off + 40U && (data[off] >> 4) == 6U) {
		u8 dscp = (u8)((((u32)(data[off] & 0x0fU) << 4) |
				((u32)(data[off + 1U] >> 4))) >> 2);
		u8 nexthdr = data[off + 6U];
		u32 l4_off = off + 40U;
		bool l4_valid = true;
		int ext_depth;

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

		for (ext_depth = 0; ext_depth < 4; ext_depth++) {
			u32 ext_len;

			if (nexthdr == 0U || nexthdr == 43U || nexthdr == 60U) {
				if (hlen < l4_off + 2U) {
					l4_valid = false;
					break;
				}
				ext_len = ((u32)data[l4_off + 1U] + 1U) * 8U;
				if (hlen < l4_off + ext_len) {
					l4_valid = false;
					break;
				}
				nexthdr = data[l4_off];
				l4_off += ext_len;
			} else if (nexthdr == 44U) {
				if (hlen < l4_off + 8U) {
					l4_valid = false;
					break;
				}
				if (get_unaligned_be16(data + l4_off + 2U) & 0xfff8U) {
					l4_valid = false;
					break;
				}
				nexthdr = data[l4_off];
				l4_off += 8U;
			} else {
				break;
			}
		}

		if (l4_valid && nexthdr == IPPROTO_ICMPV6)
			return 7;
		if (l4_valid && hlen >= l4_off + 4U &&
		    (nexthdr == IPPROTO_TCP || nexthdr == IPPROTO_UDP)) {
			u16 sp = get_unaligned_be16(data + l4_off);
			u16 dp = get_unaligned_be16(data + l4_off + 2U);

			if (sp == 53U || dp == 53U || sp == 546U || dp == 546U ||
			    sp == 547U || dp == 547U || sp == 22U || dp == 22U)
				return 7;
			if (nexthdr == IPPROTO_TCP && wire_len <= off + 80U)
				return 6;
			if (sp == 443U || dp == 443U)
				return 3;
		}
	}
	return 2;
}

/* Drain FPM tokens RED-dropped by Core 1 hardware CNPL trTCM policer (0 leaks!) */
static void bcm6856_tx_c1_drain_red_locked(struct bcm6856_xrdp_priv *priv)
{
	int budget;

	if (!priv->tx_c1_mem || !priv->fpm)
		return;
	for (budget = 0; budget < 32; budget++) {
		void __iomem *e = priv->tx_c1_mem + 0x0600U +
				  ((priv->tx_c1_red_cons & 31U) << 3);
		u32 w0 = bcm6856_be32_read(e + 0x00U);

		if (!(w0 & BIT(31)))
			break;
		{
			u32 len = bcm6856_be32_read(e + 0x04U);

			writel_relaxed(0U, e + 0x00U);
			priv->tx_c1_red_cons = (priv->tx_c1_red_cons + 1U) & 31U;
			bcm6856_fpm_free_token(priv, w0 & 0xffffU, len ? len : 64U);
		}
	}
}

/* Tap first-packet L7-candidate headers to Core 2 L7 DPI ring */
static void bcm6856_dpi_tap_raw(struct bcm6856_xrdp_priv *priv, u8 src_port,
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
			/* Filter to real L7 headers (TLS 0x16 0x03, HTTP, SSH, BitTorrent) */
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
		bcm6856_be32_write(priv->dpi_c2_prod, priv->dpi_c2_mem + 0x0044U);
		wmb();
		writel_relaxed(0U, priv->dpi_c2_wakeup);
	}
	spin_unlock_irqrestore(&priv->dpi_lock, flags);
}

static inline void bcm6856_ier_update(struct bcm6856_xrdp_priv *priv,
				      u32 set_bits, u32 clr_bits)
{
	unsigned long flags;

	spin_lock_irqsave(&priv->ier_lock, flags);
	priv->ier_mask = (priv->ier_mask & ~clr_bits) | set_bits;
	writel_relaxed(priv->ier_mask, priv->xrdp + BCM6856_XRDP_UBUS_SLV_IER);
	wmb();
	spin_unlock_irqrestore(&priv->ier_lock, flags);
}

static bool bcm6856_rx_q1_has_pending(struct bcm6856_xrdp_priv *priv)
{
	if (READ_ONCE(priv->rx_c7_active)) {
		smp_rmb();
		if (priv->rx_c7_mem) {
			u32 c7_idx = READ_ONCE(priv->rx_c7_cons) & 127U;

			if (bcm6856_be32_read(priv->rx_c7_mem + 0x0800U + (c7_idx << 4) + 0x04U))
				return true;
		}
	}
	return false;
}

static irqreturn_t bcm6856_rx_irq_handler(int irq, void *data)
{
	struct bcm6856_xrdp_priv *priv = data;
	unsigned long flags;

	spin_lock_irqsave(&priv->ier_lock, flags);
	priv->ier_mask &= ~BIT(0);
	writel_relaxed(priv->ier_mask, priv->xrdp + BCM6856_XRDP_UBUS_SLV_IER);
	writel_relaxed(BIT(0), priv->xrdp + BCM6856_XRDP_UBUS_SLV_ISR);
	wmb();
	priv->rx_irq_count++;

	if (likely(!READ_ONCE(priv->stopping) &&
		   READ_ONCE(priv->rx_running)))
		napi_schedule_irqoff(&priv->rx_napi);
	spin_unlock_irqrestore(&priv->ier_lock, flags);

	return IRQ_HANDLED;
}

static irqreturn_t bcm6856_rx_irq1_handler(int irq, void *data)
{
	struct bcm6856_xrdp_priv *priv = data;
	unsigned long flags;

	spin_lock_irqsave(&priv->ier_lock, flags);
	priv->ier_mask &= ~BIT(1);
	writel_relaxed(priv->ier_mask, priv->xrdp + BCM6856_XRDP_UBUS_SLV_IER);
	writel_relaxed(BIT(1), priv->xrdp + BCM6856_XRDP_UBUS_SLV_ISR);
	wmb();
	priv->rx_irq1_count++;

	if (likely(!READ_ONCE(priv->stopping) &&
		   READ_ONCE(priv->rx_running) &&
		   READ_ONCE(priv->rx_c7_active)))
		napi_schedule_irqoff(&priv->rx_napi1);
	spin_unlock_irqrestore(&priv->ier_lock, flags);

	return IRQ_HANDLED;
}

/*
 * PON WAN control-plane RX demux (invoked in NAPI softirq with NO hw_lock held).
 * Returns true if the frame was consumed by PLOAM / OMCI / EPON OAM-MPCP callbacks
 * and must NOT be delivered to pon0 net_device.
 */
static bool bcm6856_pon_rx_intercept(struct bcm6856_xrdp_priv *priv,
				     const u8 *data, u32 len, u32 w3)
{
	const struct bcm6856_xrdp_pon_ops *ops;
	enum bcm6856_xrdp_pon_mode mode;
	u8 wan_flow;

	if (likely(!(w3 & BCM6856_RX_META_WAN)))
		return false;

	wan_flow = (u8)((w3 >> BCM6856_RX_META_FLOW_SHIFT) &
			BCM6856_RX_META_FLOW_MASK);

	/* 1. GPON / XG-PON1 PLOAM message (W1[21] -> W3[27]) */
	if (unlikely(w3 & BCM6856_RX_META_PLOAM)) {
		rcu_read_lock();
		ops = rcu_dereference(bcm6856_pon_ops);
		if (ops && ops->rx_ploam)
			ops->rx_ploam(data, len, ops->ctx);
		rcu_read_unlock();
		priv->pon_rx_ploam++;
		return true;
	}

	mode = READ_ONCE(priv->pon_mode);

	/* 2. GPON / XG-PON1 OMCI channel (RX_FLOW exception or matched omci_flow) */
	if (mode == BCM6856_XRDP_PON_GPON || mode == BCM6856_XRDP_PON_XGPON) {
		u8 omci_flow = READ_ONCE(priv->pon_omci_flow);

		if ((w3 & BCM6856_RX_META_EXC) ||
		    (omci_flow != 0xffU && wan_flow == omci_flow)) {
			rcu_read_lock();
			ops = rcu_dereference(bcm6856_pon_ops);
			if (ops && ops->rx_omci)
				ops->rx_omci(data, len, wan_flow, ops->ctx);
			rcu_read_unlock();
			priv->pon_rx_omci++;
			return true;
		}
	}

	/* 3. 1G / 10G EPON MPCP (0x8808) & OAM (0x8809) control frames */
	if ((mode == BCM6856_XRDP_PON_EPON1G ||
	     mode == BCM6856_XRDP_PON_EPON10G) && len >= ETH_HLEN) {
		u16 et = get_unaligned_be16(data + 12);

		if (unlikely(et == 0x8808U || et == 0x8809U)) {
			rcu_read_lock();
			ops = rcu_dereference(bcm6856_pon_ops);
			if (ops && ops->rx_oam)
				ops->rx_oam(data, len, wan_flow, et, ops->ctx);
			rcu_read_unlock();
			priv->pon_rx_oam++;
			return true;
		}
	}

	return false;
}

#define BCM6856_RX_BATCH_MAX	64

/*
 * Lockless Hardware RSS Queue 1 NAPI (ARM64 CPU 1 / GIC_SPI 129 / Runner Core 7):
 * Drains Core 7's dedicated 128-slot Cacheable DDR Completion Ring completely in
 * parallel with CPU 0's Core 3 NAPI — zero shared hw_lock, zero seqlock contention,
 * zero RPS software IPIs, and zero TCP reordering (symmetric 5-tuple hash on Core 0).
 */
static int bcm6856_rx_poll_q1(struct napi_struct *napi, int budget)
{
	struct bcm6856_xrdp_priv *priv =
		container_of(napi, struct bcm6856_xrdp_priv, rx_napi1);
	struct sk_buff *batch_skbs[BCM6856_RX_BATCH_MAX];
	struct bcm6856_port *batch_ports[BCM6856_RX_BATCH_MAX];
	u32 batch_lens[BCM6856_RX_BATCH_MAX];
	int work_done = 0;

	while (work_done < budget) {
		int bcnt = 0, c7_drained = 0;
		int bmax = min_t(int, BCM6856_RX_BATCH_MAX, budget - work_done);
		int bi;

		if (unlikely(!READ_ONCE(priv->rx_c7_active)))
			break;
		smp_rmb();
		if (unlikely(!priv->rx_c7_mem || !priv->rx_c7_ddr_va))
			break;

		while (c7_drained < bmax) {
			u32 cidx = priv->rx_c7_cons & 127U;
			void __iomem *e = priv->rx_c7_mem + 0x0800U + (cidx << 4);
			u32 w1 = bcm6856_be32_read(e + 0x04U);
			u32 slot, w2, w3, len, raw_src;
			struct bcm6856_port *port;
			struct sk_buff *skb;
			bool ddr_synced = false;
			bool intercepted = false;

			if (!w1)
				break;
			dma_rmb();
			slot = bcm6856_be32_read(e + 0x00U) & 127U;
			w2 = bcm6856_be32_read(e + 0x08U);
			w3 = bcm6856_be32_read(e + 0x0cU);
			dma_rmb();
			len = (w1 >> 2) & 0x3fffU;
			raw_src = (w2 >> 25) & 0x3fU;
			priv->src_port_hits_q1[raw_src]++;

			if (unlikely((w3 & BCM6856_RX_META_WAN) &&
				     len > 0 && len <= BCM6856_RX_DMA_MAX_FRAME)) {
				size_t off = (size_t)slot << 11;
				size_t sync_len = min_t(size_t, ALIGN(len + 2U, 64U), 2048U);
				const u8 *src = (const u8 *)priv->rx_c7_ddr_va +
						off + 2U;

				dma_sync_single_for_cpu(priv->rx_c7_dma_dev ?: priv->dev,
							priv->rx_c7_ddr_pa + off,
							sync_len,
							DMA_FROM_DEVICE);
				ddr_synced = true;
				intercepted = bcm6856_pon_rx_intercept(priv, src,
								       len, w3);
			}

			if (likely(!intercepted)) {
				port = bcm6856_map_src_port(priv, raw_src, slot, w2);
				if (likely(len > 0 && len <= BCM6856_RX_DMA_MAX_FRAME &&
					   port && READ_ONCE(port->opened))) {
					skb = napi_alloc_skb(napi, len);
					if (likely(skb)) {
						size_t off = (size_t)slot << 11;
						size_t sync_len = min_t(size_t,
									ALIGN(len + 2U, 64U),
									2048U);
						const u8 *src = (const u8 *)priv->rx_c7_ddr_va +
								off + 2U;
						u8 *dst = skb_put(skb, len);

						if (!ddr_synced)
							dma_sync_single_for_cpu(
								priv->rx_c7_dma_dev ?: priv->dev,
								priv->rx_c7_ddr_pa + off,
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
							skb->priority = BCM6856_TCAM_SKB_PRIO_MAGIC |
									((w2 >> 20) & 7U);
						batch_skbs[bcnt] = skb;
						batch_ports[bcnt] = port;
						batch_lens[bcnt] = len;
						bcnt++;
						priv->rx_c7_pkts++;
					} else {
						u64_stats_update_begin(&port->rx_q1_stats.syncp);
						u64_stats_inc(&port->rx_q1_stats.rx_dropped);
						u64_stats_update_end(&port->rx_q1_stats.syncp);
					}
				} else if (port) {
					u64_stats_update_begin(&port->rx_q1_stats.syncp);
					u64_stats_inc(&port->rx_q1_stats.rx_dropped);
					u64_stats_update_end(&port->rx_q1_stats.syncp);
				}
			}

			/* Full dma_mb() orders DDR buffer reads before releasing slot to Core 7 */
			dma_mb();
			writel_relaxed(0U, e + 0x04U);
			priv->rx_c7_cons = (cidx + 1U) & 127U;
			c7_drained++;
		}

		/* Count dropped/invalid/intercepted descriptors toward budget */
		work_done += c7_drained - bcnt;

		if (c7_drained > 0) {
			wmb();
			writel_relaxed(0U, priv->xrdp + 0x7004U);
		}

		for (bi = 0; bi < bcnt; bi++) {
			struct sk_buff *skb = batch_skbs[bi];
			struct bcm6856_port *port = batch_ports[bi];
			u32 len = batch_lens[bi];

			bcm6856_dpi_tap_raw(priv, (u8)port->port_id, skb->data, len);
			skb->protocol = eth_type_trans(skb, port->ndev);

			u64_stats_update_begin(&port->rx_q1_stats.syncp);
			u64_stats_inc(&port->rx_q1_stats.rx_packets);
			u64_stats_add(&port->rx_q1_stats.rx_bytes, len);
			u64_stats_update_end(&port->rx_q1_stats.syncp);

			napi_gro_receive(napi, skb);
			work_done++;
		}

		if (c7_drained < bmax)
			break;
	}

	if (work_done < budget && napi_complete_done(napi, work_done)) {
		unsigned long flags;

		spin_lock_irqsave(&priv->ier_lock, flags);
		if (!READ_ONCE(priv->stopping) &&
		    READ_ONCE(priv->rx_running) &&
		    READ_ONCE(priv->rx_c7_active) &&
		    priv->rx_irq1 > 0) {
			writel_relaxed(BIT(1),
				       priv->xrdp + BCM6856_XRDP_UBUS_SLV_ISR);
			wmb();
			priv->ier_mask |= BIT(1);
			writel_relaxed(priv->ier_mask,
				       priv->xrdp + BCM6856_XRDP_UBUS_SLV_IER);
			wmb();
			if (bcm6856_rx_q1_has_pending(priv) &&
			    napi_schedule_prep(napi)) {
				priv->ier_mask &= ~BIT(1);
				writel_relaxed(priv->ier_mask,
					       priv->xrdp + BCM6856_XRDP_UBUS_SLV_IER);
				wmb();
				__napi_schedule_irqoff(napi);
			}
		}
		spin_unlock_irqrestore(&priv->ier_lock, flags);
	}

	return work_done;
}

static int bcm6856_rx_poll(struct napi_struct *napi, int budget)
{
	struct bcm6856_xrdp_priv *priv =
		container_of(napi, struct bcm6856_xrdp_priv, rx_napi);
	struct sk_buff *batch_skbs[BCM6856_RX_BATCH_MAX];
	struct bcm6856_port *batch_ports[BCM6856_RX_BATCH_MAX];
	u32 batch_lens[BCM6856_RX_BATCH_MAX];
	u32 batch_w3[BCM6856_RX_BATCH_MAX];
	int work_done = 0;

	while (work_done < budget) {
		int bcnt = 0, c3_drained = 0, bmax = min_t(int, BCM6856_RX_BATCH_MAX,
					   budget - work_done);
		bool ring_empty = false;
		int bi;

		/*
		 * Phase v4.0 High-Throughput RX Path: Drain Core 3 (rx_dma_engine)
		 * 128-slot Cacheable DDR Completion Ring with single-pass fused
		 * csum_partial_copy_nocheck and ZERO SBPM_NEXT / PSRAM / SBPM_FREE MMIO!
		 */
		if (READ_ONCE(priv->rx_c3_active)) {
			smp_rmb();
			if (priv->rx_c3_mem && priv->rx_c3_ddr_va) {
				while (c3_drained < bmax) {
					u32 cidx = priv->rx_c3_cons & 127U;
					void __iomem *e = priv->rx_c3_mem + 0x0800U + (cidx << 4);
					u32 w1 = bcm6856_be32_read(e + 0x04U);
					u32 slot, w2, w3, len, raw_src;
					struct bcm6856_port *port;
					struct sk_buff *skb;
					bool ddr_synced = false;
					bool intercepted = false;

					if (!w1)
						break;
					dma_rmb();
					slot = bcm6856_be32_read(e + 0x00U) & 127U;
					w2 = bcm6856_be32_read(e + 0x08U);
					w3 = bcm6856_be32_read(e + 0x0cU);
					dma_rmb();
					len = (w1 >> 2) & 0x3fffU;
					raw_src = (w2 >> 25) & 0x3fU;
					priv->src_port_hits[raw_src]++;

					if (unlikely((w3 & BCM6856_RX_META_WAN) &&
						     len > 0 && len <= BCM6856_RX_DMA_MAX_FRAME)) {
						size_t off = (size_t)slot << 11;
						size_t sync_len = min_t(size_t,
									ALIGN(len + 2U, 64U),
									2048U);
						const u8 *src = (const u8 *)priv->rx_c3_ddr_va +
								off + 2U;

						dma_sync_single_for_cpu(
							priv->rx_c3_dma_dev ?: priv->dev,
							priv->rx_c3_ddr_pa + off,
							sync_len,
							DMA_FROM_DEVICE);
						ddr_synced = true;
						intercepted = bcm6856_pon_rx_intercept(
							priv, src, len, w3);
					}

					if (likely(!intercepted)) {
						port = bcm6856_map_src_port(priv, raw_src, slot, w2);
						if (likely(len > 0 && len <= BCM6856_RX_DMA_MAX_FRAME &&
							   port && READ_ONCE(port->opened))) {
							skb = napi_alloc_skb(napi, len);
							if (likely(skb)) {
								size_t off = (size_t)slot << 11;
								size_t sync_len = min_t(size_t,
											ALIGN(len + 2U, 64U),
											2048U);
								const u8 *src = (const u8 *)priv->rx_c3_ddr_va +
										off + 2U;
								u8 *dst = skb_put(skb, len);

								/* Invalidate clean cache lines for fresh Core 3 DMA write */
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
									skb->priority = BCM6856_TCAM_SKB_PRIO_MAGIC |
											((w2 >> 20) & 7U);
								batch_skbs[bcnt] = skb;
								batch_ports[bcnt] = port;
								batch_lens[bcnt] = len;
								batch_w3[bcnt] = 0U;
								bcnt++;
								priv->rx_c3_pkts++;
							} else {
								u64_stats_update_begin(&port->rx_stats.syncp);
								u64_stats_inc(&port->rx_stats.rx_dropped);
								u64_stats_update_end(&port->rx_stats.syncp);
							}
						} else if (port) {
							u64_stats_update_begin(&port->rx_stats.syncp);
							u64_stats_inc(&port->rx_stats.rx_dropped);
							u64_stats_update_end(&port->rx_stats.syncp);
						}
					}

					/* Full dma_mb() orders DDR buffer reads before releasing slot to Core 3 */
					dma_mb();
					writel_relaxed(0U, e + 0x04U);
					priv->rx_c3_cons = (cidx + 1U) & 127U;
					c3_drained++;
				}
				/* Count dropped/invalid/intercepted descriptors toward budget */
				work_done += c3_drained - bcnt;
				/* Pipeline-wake Core 3 immediately so it refills freed slots while CPU runs GRO */
				if (c3_drained > 0) {
					wmb();
					writel_relaxed(0U, priv->xrdp + 0x3004U);
				}
			}
		}

		/* Drain Core 0 legacy SBPM ring ONLY when Core 3 is inactive (no concurrent SBPM_NEXT!) */
		if (work_done + bcnt < budget && bcnt < BCM6856_RX_BATCH_MAX &&
		    !READ_ONCE(priv->rx_c3_active)) {
		spin_lock_bh(&priv->hw_lock);
		while (bcnt < BCM6856_RX_BATCH_MAX && work_done + bcnt < budget) {
			struct bcm6856_port *port = NULL;
			struct sk_buff *skb = NULL;
			u32 start = priv->rx_idx & 0xffU;
			u32 idx, w0, w1, w2, w3, first_bn, len, raw_src;
			bool consumed = false;
			bool wan_ctrl_candidate = false;
			int tries, ret;

			/*
			 * Strict FIFO consumption: once locked onto Runner's HW write
			 * pointer (rx_synced == true), ONLY inspect head slot rx_idx.
			 */
			for (tries = 0;
			     tries < (priv->rx_synced ? 1 : BCM6856_BBH_RX_RING_ENTRIES);
			     tries++) {
				void __iomem *e;

				idx = (start + (u32)tries * 4U) & 0xffU;
				e = priv->bbh + BCM6856_BBH_RX_RING + (idx << 2);

				w1 = bcm6856_be32_read(e + 0x04);
				if (!w1)
					continue;

				dma_rmb();
				w0 = bcm6856_be32_read(e + 0x00);
				w2 = bcm6856_be32_read(e + 0x08);
				w3 = bcm6856_be32_read(e + 0x0c);
				dma_rmb();

				/*
				 * Ownership release: Runner checks [r17+4] == 0 and
				 * unconditionally rewrites +8/+12/+0/+4 on publish.
				 * Clearing +4 alone cuts RX descriptor MMIO writes 4x.
				 */
				writel_relaxed(0, e + 0x04);

				priv->rx_idx = (idx + 4U) & 0xffU;
				priv->rx_synced = true;
				consumed = true;
				first_bn = (w0 >> 14) & 0xffffU;
				len = (w1 >> 2) & 0x3fffU;
				raw_src = (w2 >> 25) & 0x3fU;
				priv->src_port_hits[raw_src]++;

				port = bcm6856_map_src_port(priv, raw_src, w0, w2);

				if (unlikely(w3 & BCM6856_RX_META_WAN)) {
					enum bcm6856_xrdp_pon_mode m = READ_ONCE(priv->pon_mode);
					u8 wf = (u8)((w3 >> BCM6856_RX_META_FLOW_SHIFT) &
						     BCM6856_RX_META_FLOW_MASK);

					wan_ctrl_candidate =
						!!(w3 & (BCM6856_RX_META_PLOAM |
							 BCM6856_RX_META_EXC)) ||
						(READ_ONCE(priv->pon_omci_flow) != 0xffU &&
						 wf == READ_ONCE(priv->pon_omci_flow)) ||
						m == BCM6856_XRDP_PON_EPON1G ||
						m == BCM6856_XRDP_PON_EPON10G;
				}

				if (unlikely(!len || len > BCM6856_MAX_FRAME ||
					     first_bn >= BCM6856_SBPM_NULL ||
					     (!wan_ctrl_candidate &&
					      (!port || !READ_ONCE(port->opened))))) {
					if (first_bn < BCM6856_SBPM_NULL)
						bcm6856_sbpm_free_async(priv, (u16)first_bn);
					if (port) {
						u64_stats_update_begin(&port->rx_stats.syncp);
						u64_stats_inc(&port->rx_stats.rx_dropped);
						u64_stats_update_end(&port->rx_stats.syncp);
					}
					break;
				}

				/* Copy SBPM chain directly into per-CPU NAPI skb (zero rx_bounce copy) */
				skb = napi_alloc_skb(napi, len);
				if (unlikely(!skb)) {
					bcm6856_sbpm_free_async(priv, (u16)first_bn);
					if (port) {
						u64_stats_update_begin(&port->rx_stats.syncp);
						u64_stats_inc(&port->rx_stats.rx_dropped);
						u64_stats_update_end(&port->rx_stats.syncp);
					}
					break;
				}

				ret = bcm6856_sbpm_copy_chain(priv, (u16)first_bn,
							      skb_put(skb, len), len);
				/* Pipeline SBPM_FREE while Linux runs eth_type_trans + GRO */
				bcm6856_sbpm_free_async(priv, (u16)first_bn);
				if (unlikely(ret)) {
					dev_kfree_skb_any(skb);
					skb = NULL;
					if (port) {
						u64_stats_update_begin(&port->rx_stats.syncp);
						u64_stats_inc(&port->rx_stats.rx_errors);
						u64_stats_update_end(&port->rx_stats.syncp);
					}
					break;
				}
				if (unlikely(w2 & BIT(23)))
					skb->priority = BCM6856_TCAM_SKB_PRIO_MAGIC |
							((w2 >> 20) & 7U);

				batch_skbs[bcnt] = skb;
				batch_ports[bcnt] = port;
				batch_lens[bcnt] = len;
				batch_w3[bcnt] = w3;
				bcnt++;
				break;
			}

			if (!consumed) {
				ring_empty = true;
				break;
			}
			if (!skb) {
				work_done++;
				if (work_done + bcnt >= budget)
					break;
			}
		}
		spin_unlock_bh(&priv->hw_lock);
		} else {
			ring_empty = (c3_drained < bmax);
		}

		for (bi = 0; bi < bcnt; bi++) {
			struct sk_buff *skb = batch_skbs[bi];
			struct bcm6856_port *port = batch_ports[bi];
			u32 len = batch_lens[bi];
			u32 w3 = batch_w3[bi];

			if (unlikely(w3 & BCM6856_RX_META_WAN)) {
				if (bcm6856_pon_rx_intercept(priv, skb->data,
							     len, w3)) {
					dev_kfree_skb_any(skb);
					work_done++;
					continue;
				}
				if (unlikely(!port || !READ_ONCE(port->opened))) {
					dev_kfree_skb_any(skb);
					if (port) {
						u64_stats_update_begin(&port->rx_stats.syncp);
						u64_stats_inc(&port->rx_stats.rx_dropped);
						u64_stats_update_end(&port->rx_stats.syncp);
					}
					work_done++;
					continue;
				}
			}

			bcm6856_dpi_tap_raw(priv, (u8)port->port_id, skb->data, len);
			if (unlikely(skb->ip_summed == CHECKSUM_NONE) &&
			    (port->ndev->features & NETIF_F_RXCSUM) &&
			    len > ETH_HLEN) {
				/* Legacy Core 0 SBPM copy path: fold CHECKSUM_COMPLETE */
				skb->csum = csum_partial(skb->data + ETH_HLEN,
							 len - ETH_HLEN, 0);
				skb->ip_summed = CHECKSUM_COMPLETE;
				skb->csum_complete_sw = 1;
			}
			skb->protocol = eth_type_trans(skb, port->ndev);

			u64_stats_update_begin(&port->rx_stats.syncp);
			u64_stats_inc(&port->rx_stats.rx_packets);
			u64_stats_add(&port->rx_stats.rx_bytes, len);
			u64_stats_update_end(&port->rx_stats.syncp);

			napi_gro_receive(napi, skb);
			work_done++;
		}

		if (ring_empty)
			break;
	}

	/* Finalize any trailing pipelined SBPM_FREE from the last RX packet */
	if (unlikely(priv->sbpm_free_pending)) {
		spin_lock_bh(&priv->hw_lock);
		bcm6856_sbpm_free_wait(priv);
		spin_unlock_bh(&priv->hw_lock);
	}

	if (!READ_ONCE(priv->use_rx_irq)) {
		if (work_done > 0) {
			priv->idle_polls = 0;
			priv->poll_interval_ns = BCM6856_POLL_FAST_NS;
		} else {
			priv->idle_polls++;
			if (priv->idle_polls < 40) {
				priv->poll_interval_ns = BCM6856_POLL_FAST_NS;
			} else if (priv->idle_polls < 100) {
				priv->poll_interval_ns = BCM6856_POLL_MED_NS;
			} else {
				priv->poll_interval_ns = BCM6856_POLL_IDLE_NS;
				if (priv->idle_polls >= 500) {
					priv->rx_synced = false;
					priv->idle_polls = 100;
				}
			}
		}
	}

	if (work_done < budget && napi_complete_done(napi, work_done)) {
		unsigned long flags;

		spin_lock_irqsave(&priv->ier_lock, flags);
		if (!READ_ONCE(priv->stopping) &&
		    READ_ONCE(priv->rx_running)) {
			if (READ_ONCE(priv->use_rx_irq)) {
				writel_relaxed(BIT(0),
					       priv->xrdp + BCM6856_XRDP_UBUS_SLV_ISR);
				wmb();
				priv->ier_mask |= BIT(0);
				writel_relaxed(priv->ier_mask,
					       priv->xrdp + BCM6856_XRDP_UBUS_SLV_IER);
				wmb();
				/* Race-free head recheck after unmasking GIC_SPI 128 */
				if (bcm6856_rx_has_pending(priv) &&
				    napi_schedule_prep(napi)) {
					priv->ier_mask &= ~BIT(0);
					writel_relaxed(priv->ier_mask,
						       priv->xrdp + BCM6856_XRDP_UBUS_SLV_IER);
					wmb();
					__napi_schedule_irqoff(napi);
				}
			} else {
				hrtimer_start(&priv->rx_timer,
					      ns_to_ktime(priv->poll_interval_ns),
					      HRTIMER_MODE_REL);
			}
		}
		spin_unlock_irqrestore(&priv->ier_lock, flags);
	}

	return work_done;
}

static enum hrtimer_restart bcm6856_rx_timer_cb(struct hrtimer *timer)
{
	struct bcm6856_xrdp_priv *priv =
		container_of(timer, struct bcm6856_xrdp_priv, rx_timer);

	if (!READ_ONCE(priv->stopping) && READ_ONCE(priv->rx_running))
		napi_schedule(&priv->rx_napi);

	return HRTIMER_NORESTART;
}

/* Must be called with priv->state_lock held */
static void bcm6856_rx_engine_update_locked(struct bcm6856_xrdp_priv *priv)
{
	bool need = (priv->open_ports_mask != 0U) || priv->pon_configured;
	unsigned long flags;

	if (need && !priv->rx_running) {
		priv->poll_interval_ns = BCM6856_POLL_FAST_NS;
		napi_enable(&priv->rx_napi);
		if (priv->napi_dev1)
			napi_enable(&priv->rx_napi1);
		spin_lock_irqsave(&priv->ier_lock, flags);
		WRITE_ONCE(priv->rx_running, true);
		if (READ_ONCE(priv->use_rx_irq)) {
			u32 mask = BIT(0);

			if (READ_ONCE(priv->rx_c7_active) && priv->rx_irq1 > 0)
				mask |= BIT(1);
			writel_relaxed(mask,
				       priv->xrdp + BCM6856_XRDP_UBUS_SLV_ISR);
			wmb();
			priv->ier_mask |= mask;
			writel_relaxed(priv->ier_mask,
				       priv->xrdp + BCM6856_XRDP_UBUS_SLV_IER);
			wmb();
			napi_schedule_irqoff(&priv->rx_napi);
			if (mask & BIT(1))
				napi_schedule_irqoff(&priv->rx_napi1);
		} else {
			hrtimer_start(&priv->rx_timer,
				      ns_to_ktime(priv->poll_interval_ns),
				      HRTIMER_MODE_REL);
		}
		spin_unlock_irqrestore(&priv->ier_lock, flags);
	} else if (!need && priv->rx_running) {
		spin_lock_irqsave(&priv->ier_lock, flags);
		WRITE_ONCE(priv->rx_running, false);
		priv->ier_mask &= ~(BIT(0) | BIT(1));
		writel_relaxed(priv->ier_mask,
			       priv->xrdp + BCM6856_XRDP_UBUS_SLV_IER);
		wmb();
		spin_unlock_irqrestore(&priv->ier_lock, flags);

		if (priv->rx_irq > 0)
			synchronize_irq(priv->rx_irq);
		if (priv->rx_irq1 > 0)
			synchronize_irq(priv->rx_irq1);
		napi_disable(&priv->rx_napi);
		if (priv->napi_dev1)
			napi_disable(&priv->rx_napi1);
		hrtimer_cancel(&priv->rx_timer);
	}
}

/* ------------------------------------------------------------------
 * net_device_ops
 * ------------------------------------------------------------------ */

static int bcm6856_ndo_open(struct net_device *ndev)
{
	struct bcm6856_port *port = netdev_priv(ndev);
	struct bcm6856_xrdp_priv *priv = port->priv;

	if (port->is_pon) {
		/* pon0 has no PHY/UNIMAC; sync SMAC slot 6 and preserve O5 carrier */
		bcm6856_unimac_set_mac(priv, port->port_id, ndev->dev_addr);

		mutex_lock(&priv->state_lock);
		WRITE_ONCE(port->opened, true);
		WRITE_ONCE(priv->open_ports_mask,
			   priv->open_ports_mask | BIT(port->port_id));
		bcm6856_rx_engine_update_locked(priv);
		if (READ_ONCE(port->link))
			netif_carrier_on(ndev);
		else
			netif_carrier_off(ndev);
		mutex_unlock(&priv->state_lock);

		if (!READ_ONCE(priv->tx_pktgen_quiesced))
			netif_start_queue(ndev);
		return 0;
	}

	if (!port->phy_np) {
		netdev_err(ndev, "missing PHY device-tree reference\n");
		return -ENODEV;
	}

	port->phydev = of_phy_connect(ndev, port->phy_np, bcm6856_adjust_link,
				      0, port->phy_mode);
	if (!port->phydev) {
		netdev_err(ndev, "failed to connect PHY\n");
		return -ENODEV;
	}

	if (port->is_2p5g) {
		/*
		 * Match stock BCM6856 port 5 DT (caps-no-hdx): SGMIIPLUS2 runs
		 * fixed full-duplex across 2500/1000/100/10 Mbps, so strip all
		 * half-duplex modes from both YT8821C and RTL8221B.
		 */
		phy_remove_link_mode(port->phydev,
				     ETHTOOL_LINK_MODE_10baseT_Half_BIT);
		phy_remove_link_mode(port->phydev,
				     ETHTOOL_LINK_MODE_100baseT_Half_BIT);
		phy_remove_link_mode(port->phydev,
				     ETHTOOL_LINK_MODE_1000baseT_Half_BIT);
		/* Apply TEWA-1108V 2.5G PHY tuning (YT8821C or RTL8221B) post config_init() */
		bcm6856_ext_phy_apply_board_tuning(port->phydev);
	} else {
		phy_set_max_speed(port->phydev, SPEED_1000);
	}

	phy_attached_info(port->phydev);

	WRITE_ONCE(port->link, 0);
	port->speed = SPEED_UNKNOWN;
	port->duplex = DUPLEX_UNKNOWN;

	bcm6856_unimac_set_mac(priv, port->port_id, ndev->dev_addr);
	bcm6856_unimac_set_enable(priv, port->port_id, false);

	mutex_lock(&priv->state_lock);
	spin_lock_bh(&priv->tx_lock);
	if (!priv->tx_ring_active) {
		u8 hw_seq = readb_relaxed(priv->bbh + BCM6856_BBH_TX_SEQ +
					  port->port_id);
		u8 fp_cnt = readb_relaxed(priv->bbh + BCM6856_BBH_FP_TX_CNT +
					  port->port_id);
		priv->tx_seq[port->port_id] = (u8)(hw_seq - fp_cnt);
		writeb_relaxed(priv->tx_seq[port->port_id],
			       priv->bbh + BCM6856_BBH_HOST_TX_CNT +
			       port->port_id);
	}
	spin_unlock_bh(&priv->tx_lock);

	WRITE_ONCE(port->opened, true);
	WRITE_ONCE(priv->open_ports_mask,
		   priv->open_ports_mask | BIT(port->port_id));
	bcm6856_rx_engine_update_locked(priv);
	mutex_unlock(&priv->state_lock);

	if (!READ_ONCE(priv->tx_pktgen_quiesced))
		netif_start_queue(ndev);
	phy_start(port->phydev);
	return 0;
}

static int bcm6856_ndo_stop(struct net_device *ndev)
{
	struct bcm6856_port *port = netdev_priv(ndev);
	struct bcm6856_xrdp_priv *priv = port->priv;

	/* Lockless queue stop (R-MAC-01: never netif_tx_disable()) */
	netif_tx_stop_all_queues(ndev);

	if (!port->is_pon) {
		if (port->phydev) {
			phy_stop(port->phydev);
			phy_disconnect(port->phydev);
			port->phydev = NULL;
		}
		bcm6856_unimac_set_enable(priv, port->port_id, false);
		WRITE_ONCE(port->link, 0);
	}

	/*
	 * R-NETDEV-01: closing pon0 NEVER resets shared DMA0/SDMA0/Runner
	 * or tears down active BBH_RX_WAN/BBH_TX_WAN (network restart safe!).
	 */
	mutex_lock(&priv->state_lock);
	WRITE_ONCE(port->opened, false);
	WRITE_ONCE(priv->open_ports_mask,
		   priv->open_ports_mask & ~BIT(port->port_id));
	bcm6856_rx_engine_update_locked(priv);
	mutex_unlock(&priv->state_lock);

	return 0;
}

/* Caller must hold priv->tx_lock */
static inline void bcm6856_tx_flush_doorbell_locked(struct bcm6856_xrdp_priv *priv)
{
	if (likely(!priv->tx_doorbell_pending))
		return;

	wmb();
	if (priv->tx_core1_active && priv->tx_c1_wakeup)
		writel_relaxed(0U, priv->tx_c1_wakeup);
	else
		writel_relaxed(1U, priv->xrdp + BCM6856_XRDP_QM_DOORBELL);
	priv->tx_doorbell_pending = 0;
}

static netdev_tx_t bcm6856_ndo_start_xmit(struct sk_buff *skb,
					  struct net_device *ndev)
{
	struct bcm6856_port *port = netdev_priv(ndev);
	struct bcm6856_xrdp_priv *priv = port->priv;
	u8 pad_buf[ETH_ZLEN];
	const u8 *src;
	u32 len, port_id = port->port_id;
	u32 tx_egress, tx_w2_fpm, tx_w2_sbpm_hi;
	u8 wan_tcont = 0, wan_flow = 0;
	u16 first_bn = 0, last_bn = 0, hdr16 = 0;
	u8 nblk = 0;
	int i, ret;

	if (unlikely(READ_ONCE(priv->tx_pktgen_quiesced)))
		return NETDEV_TX_BUSY;

	if (unlikely(!READ_ONCE(port->link) ||
		     (port->is_pon && !READ_ONCE(priv->pon_tx_en)) ||
		     !skb->len || skb->len > BCM6856_MAX_FRAME)) {
		spin_lock_bh(&priv->tx_lock);
		bcm6856_tx_flush_doorbell_locked(priv);
		u64_stats_update_begin(&port->tx_stats.syncp);
		u64_stats_inc(&port->tx_stats.tx_dropped);
		u64_stats_update_end(&port->tx_stats.syncp);
		spin_unlock_bh(&priv->tx_lock);
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	if (port->is_pon) {
		wan_tcont = READ_ONCE(priv->pon_def_tcont);
		wan_flow = READ_ONCE(priv->pon_def_flow);
		tx_egress = 0x2eU | ((u32)wan_tcont << 6);
		tx_w2_fpm = (u32)wan_flow << 18;
		tx_w2_sbpm_hi = 0x40000000U | tx_w2_fpm;
	} else {
		tx_egress = 0x20U + (port_id << 6);
		tx_w2_fpm = 0U;
		tx_w2_sbpm_hi = 0x40000000U;
	}

	len = max_t(u32, skb->len, ETH_ZLEN);

	/* Phase E CNPL Hardware QoS Policer: 1-branch fast skip when unlimited */
	/* When Core 1 tx_qos_engine is active, Core 1 executes HW CNPL directly! */
	if (unlikely(!READ_ONCE(priv->tx_core1_active) &&
		     (READ_ONCE(bcm6856_policer_mask) & BIT(port_id)))) {
		const struct bcm6856_rnr_offload_ops *ops;
		bool drop = false;

		rcu_read_lock();
		ops = rcu_dereference(bcm6856_offload_ops);
		if (ops && ops->police_tx && ops->police_tx(port_id, (u16)len) == 0)
			drop = true;
		rcu_read_unlock();
		if (drop) {
			spin_lock_bh(&priv->tx_lock);
			bcm6856_tx_flush_doorbell_locked(priv);
			u64_stats_update_begin(&port->tx_stats.syncp);
			u64_stats_inc(&port->tx_stats.tx_dropped);
			u64_stats_update_end(&port->tx_stats.syncp);
			spin_unlock_bh(&priv->tx_lock);
			dev_kfree_skb_any(skb);
			return NETDEV_TX_OK;
		}
	}

	/*
	 * Phase A/D Fast Path: Lock-free FPM Pool 2 (2048 B) DDR TX with
	 * zero-linearize SG copy directly into FPM buffer, hardware auto-free
	 * by BBH_TX_LAN/WAN (abs=0, target_mem_0=0), and xmit_more doorbell batching.
	 */
	if (likely(READ_ONCE(priv->fpm_tx_ready))) {
		u32 raw_tok = readl_relaxed(priv->fpm + BCM6856_FPM_ALLOC_POOL2);

		if (likely(raw_tok & BIT(31))) {
			u32 fpm_idx = (raw_tok >> 12) & 0xffffU;
			size_t fpm_off = (size_t)fpm_idx * BCM6856_FPM_CHUNK_SIZE;

			if (likely(fpm_off + 2048U <= priv->fpm_size)) {
				u8 *fpm_dst = (u8 *)priv->fpm_pool + fpm_off;
				bool xmit_more = netdev_xmit_more();

				if (unlikely(skb_is_nonlinear(skb)))
					skb_copy_bits(skb, 0, fpm_dst, skb->len);
				else
					memcpy(fpm_dst, skb->data, skb->len);
				if (unlikely(skb->len < ETH_ZLEN))
					memset(fpm_dst + skb->len, 0,
					       ETH_ZLEN - skb->len);
				dma_wmb();

				/* Tap outbound L7 requests using cached skb->data (avoid WC fpm_dst read!) */
				if (likely(skb_headlen(skb) >= min_t(u32, skb->len, 240U)))
					bcm6856_dpi_tap_raw(priv, (u8)port_id, skb->data,
							    skb_headlen(skb));
				else
					bcm6856_dpi_tap_raw(priv, (u8)port_id, fpm_dst, len);

				spin_lock_bh(&priv->tx_lock);
				if (likely(priv->tx_core1_active && priv->tx_c1_mem &&
					   priv->tx_c1_wakeup)) {
					u8 q = bcm6856_classify_tx_queue(skb) & 7U;
					u32 sidx;
					void __iomem *slot;
					u32 max_spin;

					/* R-NETDEV-01: reserve Core 1 Q7 strictly for OMCI/OAM/MPCP raw TX */
					if (port->is_pon && q >= 7U)
						q = 6U;
					sidx = priv->tx_c1_prod[q] & 31U;
					slot = priv->tx_c1_mem + 0x0800U +
					       ((u32)q << 9) + (sidx << 4);
					max_spin = (q >= 6U) ? 96U : 16U;

					bcm6856_tx_c1_drain_red_locked(priv);

					for (i = 0; i < (int)max_spin; i++) {
						if (likely(bcm6856_be32_read(slot + 0x00) == 0))
							break;
						if (unlikely(priv->tx_doorbell_pending ||
							     i == 0 || i == 64)) {
							wmb();
							writel_relaxed(0U, priv->tx_c1_wakeup);
							priv->tx_doorbell_pending = 0;
						}
						if (i < 64)
							cpu_relax();
						else
							udelay(2);
					}

					if (unlikely(i == (int)max_spin)) {
						bcm6856_tx_flush_doorbell_locked(priv);
						u64_stats_update_begin(&port->tx_stats.syncp);
						u64_stats_inc(&port->tx_stats.tx_dropped);
						u64_stats_update_end(&port->tx_stats.syncp);
						spin_unlock_bh(&priv->tx_lock);
						bcm6856_fpm_free_token(priv, fpm_idx, len);
						dev_kfree_skb_any(skb);
						return NETDEV_TX_OK;
					}

					bcm6856_be32_write(tx_egress, slot + 0x04);
					bcm6856_be32_write(tx_w2_fpm, slot + 0x08);
					bcm6856_be32_write(fpm_idx, slot + 0x0c);
					dma_wmb();
					bcm6856_be32_write(0x80000000U | (len & 0x3fffU),
							   slot + 0x00);
					priv->tx_c1_prod[q] = (sidx + 1U) & 31U;
					priv->fpm_tx_pkts++;
					priv->tx_doorbell_pending++;
					if (!xmit_more ||
					    priv->tx_doorbell_pending >= 16U) {
						wmb();
						writel_relaxed(0U, priv->tx_c1_wakeup);
						priv->tx_doorbell_pending = 0;
					}
				} else if (likely(priv->tx_ring_active)) {
					u32 sidx = priv->tx_ring_prod &
						   (BCM6856_BBH_HOST_TX_ENTRIES - 1U);
					void __iomem *slot =
						priv->bbh + BCM6856_BBH_HOST_TX_RING +
						(sidx << 4);

					/*
					 * Phase E 64-slot non-blocking ring: Runner Thread 1
					 * paces BBH_TX PD FIFO (<6 in-flight) in SRAM so ARM64
					 * never stalls on BBH_TX_SEQ and can burst all 64 slots.
					 */
					for (i = 0; i < 400; i++) {
						if (likely(bcm6856_be32_read(slot + 0x00) == 0))
							break;
						if (unlikely(priv->tx_doorbell_pending ||
							     i == 100 || i == 250)) {
							wmb();
							writel_relaxed(1, priv->xrdp +
								       BCM6856_XRDP_QM_DOORBELL);
							priv->tx_doorbell_pending = 0;
						}
						if (i < 100)
							cpu_relax();
						else
							udelay(2);
					}

					if (unlikely(i == 400)) {
						bcm6856_tx_flush_doorbell_locked(priv);
						u64_stats_update_begin(&port->tx_stats.syncp);
						u64_stats_inc(&port->tx_stats.tx_errors);
						u64_stats_update_end(&port->tx_stats.syncp);
						spin_unlock_bh(&priv->tx_lock);
						bcm6856_fpm_free_token(priv, fpm_idx, len);
						dev_kfree_skb_any(skb);
						return NETDEV_TX_OK;
					}

					bcm6856_be32_write(tx_egress, slot + 0x04);
					bcm6856_be32_write(tx_w2_fpm, slot + 0x08);
					bcm6856_be32_write(fpm_idx, slot + 0x0c);
					dma_wmb();
					/* Commit non-zero W1 LAST before doorbell */
					bcm6856_be32_write(0x80000000U | (len & 0x3fffU),
							   slot + 0x00);
					priv->tx_ring_prod =
						(sidx + 1U) &
						(BCM6856_BBH_HOST_TX_ENTRIES - 1U);
					priv->fpm_tx_pkts++;
					priv->tx_doorbell_pending++;
					if (!xmit_more ||
					    priv->tx_doorbell_pending >= 16U) {
						wmb();
						writel_relaxed(1, priv->xrdp +
							       BCM6856_XRDP_QM_DOORBELL);
						priv->tx_doorbell_pending = 0;
					}
				} else {
					for (i = 0; i < 200; i++) {
						u8 hw_seq, fp_cnt, sw_cnt, out;

						if (port->is_pon) {
							hw_seq = readb_relaxed(
								priv->bbh + BCM6856_BBH_WAN_TX_SEQ +
								wan_tcont);
							sw_cnt = readb_relaxed(
								priv->bbh + BCM6856_BBH_WAN_HOST_TX_CNT +
								wan_tcont);
							fp_cnt = readb_relaxed(
								priv->bbh + BCM6856_BBH_WAN_FP_TX_CNT +
								wan_tcont);
						} else {
							hw_seq = readb_relaxed(
								priv->bbh + BCM6856_BBH_TX_SEQ +
								port_id);
							sw_cnt = priv->tx_seq[port_id];
							fp_cnt = readb_relaxed(
								priv->bbh + BCM6856_BBH_FP_TX_CNT +
								port_id);
						}
						out = (u8)((sw_cnt + fp_cnt) - hw_seq);

						hdr16 = bcm6856_be16_read(
							priv->bbh + BCM6856_BBH_TX_HDR_LEN16) &
							0x3fffU;
						if (hdr16 == 0 && out <= 6)
							break;
						if (i < 50)
							cpu_relax();
						else
							udelay(5);
					}

					if (unlikely(i == 200)) {
						bcm6856_tx_flush_doorbell_locked(priv);
						u64_stats_update_begin(&port->tx_stats.syncp);
						u64_stats_inc(&port->tx_stats.tx_errors);
						u64_stats_update_end(&port->tx_stats.syncp);
						spin_unlock_bh(&priv->tx_lock);
						bcm6856_fpm_free_token(priv, fpm_idx, len);
						dev_kfree_skb_any(skb);
						return NETDEV_TX_OK;
					}

					for (i = 0; i < 32; i += 4)
						writel_relaxed(0, priv->bbh + BCM6856_BBH_TX_HDR + i);
					wmb();
					bcm6856_be32_write(fpm_idx,
							   priv->bbh + BCM6856_BBH_TX_HDR + 0x0c);
					bcm6856_be32_write(tx_w2_fpm,
							   priv->bbh + BCM6856_BBH_TX_HDR + 0x08);
					bcm6856_be32_write(tx_egress,
							   priv->bbh + BCM6856_BBH_TX_EGRESS);
					wmb();
					bcm6856_be32_write(0x80000000U | (len & 0x3fffU),
							   priv->bbh + BCM6856_BBH_TX_HDR + 0x04);
					if (port->is_pon) {
						u8 hc = readb_relaxed(
							priv->bbh + BCM6856_BBH_WAN_HOST_TX_CNT +
							wan_tcont);
						writeb_relaxed((u8)(hc + 1U),
							       priv->bbh + BCM6856_BBH_WAN_HOST_TX_CNT +
							       wan_tcont);
					}
					priv->tx_seq[port_id]++;
					writeb_relaxed(priv->tx_seq[port_id],
						       priv->bbh + BCM6856_BBH_HOST_TX_CNT +
						       port_id);
					priv->fpm_tx_pkts++;
					wmb();
					writel_relaxed(1, priv->xrdp + BCM6856_XRDP_QM_DOORBELL);
					wmb();
				}
				u64_stats_update_begin(&port->tx_stats.syncp);
				u64_stats_inc(&port->tx_stats.tx_packets);
				u64_stats_add(&port->tx_stats.tx_bytes, skb->len);
				u64_stats_update_end(&port->tx_stats.syncp);
				spin_unlock_bh(&priv->tx_lock);

				dev_consume_skb_any(skb);
				return NETDEV_TX_OK;
			}
			bcm6856_fpm_free_token(priv, fpm_idx, len);
		}
		spin_lock_bh(&priv->tx_lock);
		priv->fpm_tx_alloc_fail++;
		spin_unlock_bh(&priv->tx_lock);
	}

	if (skb_linearize(skb)) {
		spin_lock_bh(&priv->tx_lock);
		bcm6856_tx_flush_doorbell_locked(priv);
		u64_stats_update_begin(&port->tx_stats.syncp);
		u64_stats_inc(&port->tx_stats.tx_dropped);
		u64_stats_update_end(&port->tx_stats.syncp);
		spin_unlock_bh(&priv->tx_lock);
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	len = skb->len;
	if (len < ETH_ZLEN) {
		memset(pad_buf, 0, sizeof(pad_buf));
		memcpy(pad_buf, skb->data, len);
		src = pad_buf;
		len = ETH_ZLEN;
	} else {
		src = skb->data;
	}

	/* Fallback Path: SBPM PSRAM TX (outer hw_lock -> inner tx_lock) */
	spin_lock_bh(&priv->hw_lock);
	spin_lock(&priv->tx_lock);

	if (priv->tx_core1_active && priv->tx_c1_mem && priv->tx_c1_wakeup) {
		u8 q = bcm6856_classify_tx_queue(skb) & 7U;
		u32 sidx;
		void __iomem *slot;
		u32 max_spin;

		if (port->is_pon && q >= 7U)
			q = 6U;
		sidx = priv->tx_c1_prod[q] & 31U;
		slot = priv->tx_c1_mem + 0x0800U + ((u32)q << 9) + (sidx << 4);
		max_spin = (q >= 6U) ? 96U : 16U;

		bcm6856_tx_c1_drain_red_locked(priv);

		for (i = 0; i < (int)max_spin; i++) {
			if (bcm6856_be32_read(slot + 0x00) == 0)
				break;
			if (unlikely(priv->tx_doorbell_pending ||
				     i == 0 || i == 64)) {
				wmb();
				writel_relaxed(0U, priv->tx_c1_wakeup);
				priv->tx_doorbell_pending = 0;
			}
			if (i < 64)
				cpu_relax();
			else
				udelay(2);
		}
		if (i == (int)max_spin) {
			bcm6856_tx_flush_doorbell_locked(priv);
			u64_stats_update_begin(&port->tx_stats.syncp);
			u64_stats_inc(&port->tx_stats.tx_dropped);
			u64_stats_update_end(&port->tx_stats.syncp);
			spin_unlock(&priv->tx_lock);
			spin_unlock_bh(&priv->hw_lock);
			dev_kfree_skb_any(skb);
			return NETDEV_TX_OK;
		}

		ret = bcm6856_sbpm_alloc_chain(priv, len, 0, src,
					       &first_bn, &last_bn, &nblk);
		if (ret) {
			bcm6856_tx_flush_doorbell_locked(priv);
			u64_stats_update_begin(&port->tx_stats.syncp);
			u64_stats_inc(&port->tx_stats.tx_dropped);
			u64_stats_update_end(&port->tx_stats.syncp);
			spin_unlock(&priv->tx_lock);
			spin_unlock_bh(&priv->hw_lock);
			dev_kfree_skb_any(skb);
			return NETDEV_TX_OK;
		}

		bcm6856_be32_write(tx_egress, slot + 0x04);
		bcm6856_be32_write(tx_w2_sbpm_hi | last_bn, slot + 0x08);
		bcm6856_be32_write(0x40000000U | first_bn, slot + 0x0c);
		dma_wmb();
		bcm6856_be32_write(0x80000000U | ((u32)nblk << 14) | (len & 0x3fffU),
				   slot + 0x00);
		priv->tx_c1_prod[q] = (sidx + 1U) & 31U;
		priv->sbpm_tx_pkts++;
		priv->tx_doorbell_pending = 0;
		wmb();
		writel_relaxed(0U, priv->tx_c1_wakeup);
		wmb();
	} else if (priv->tx_ring_active) {
		u32 sidx = priv->tx_ring_prod & (BCM6856_BBH_HOST_TX_ENTRIES - 1U);
		void __iomem *slot = priv->bbh + BCM6856_BBH_HOST_TX_RING + (sidx << 4);

		for (i = 0; i < 400; i++) {
			if (bcm6856_be32_read(slot + 0x00) == 0)
				break;
			if (unlikely(priv->tx_doorbell_pending ||
				     i == 100 || i == 250)) {
				wmb();
				writel_relaxed(1, priv->xrdp +
					       BCM6856_XRDP_QM_DOORBELL);
				priv->tx_doorbell_pending = 0;
			}
			if (i < 100)
				cpu_relax();
			else
				udelay(2);
		}
		if (i == 400) {
			bcm6856_tx_flush_doorbell_locked(priv);
			u64_stats_update_begin(&port->tx_stats.syncp);
			u64_stats_inc(&port->tx_stats.tx_errors);
			u64_stats_update_end(&port->tx_stats.syncp);
			spin_unlock(&priv->tx_lock);
			spin_unlock_bh(&priv->hw_lock);
			dev_kfree_skb_any(skb);
			return NETDEV_TX_OK;
		}

		ret = bcm6856_sbpm_alloc_chain(priv, len, 0, src,
					       &first_bn, &last_bn, &nblk);
		if (ret) {
			bcm6856_tx_flush_doorbell_locked(priv);
			u64_stats_update_begin(&port->tx_stats.syncp);
			u64_stats_inc(&port->tx_stats.tx_dropped);
			u64_stats_update_end(&port->tx_stats.syncp);
			spin_unlock(&priv->tx_lock);
			spin_unlock_bh(&priv->hw_lock);
			dev_kfree_skb_any(skb);
			return NETDEV_TX_OK;
		}

		bcm6856_be32_write(tx_egress, slot + 0x04);
		bcm6856_be32_write(tx_w2_sbpm_hi | last_bn, slot + 0x08);
		bcm6856_be32_write(0x40000000U | first_bn, slot + 0x0c);
		dma_wmb();
		bcm6856_be32_write(0x80000000U | ((u32)nblk << 14) | (len & 0x3fffU),
				   slot + 0x00);
		priv->tx_ring_prod = (sidx + 1U) & (BCM6856_BBH_HOST_TX_ENTRIES - 1U);
		priv->sbpm_tx_pkts++;
		priv->tx_doorbell_pending = 0;
		wmb();
		writel_relaxed(1, priv->xrdp + BCM6856_XRDP_QM_DOORBELL);
		wmb();
	} else {
		for (i = 0; i < 200; i++) {
			u8 hw_seq, fp_cnt, sw_cnt, out;

			if (port->is_pon) {
				hw_seq = readb_relaxed(
					priv->bbh + BCM6856_BBH_WAN_TX_SEQ +
					wan_tcont);
				sw_cnt = readb_relaxed(
					priv->bbh + BCM6856_BBH_WAN_HOST_TX_CNT +
					wan_tcont);
				fp_cnt = readb_relaxed(
					priv->bbh + BCM6856_BBH_WAN_FP_TX_CNT +
					wan_tcont);
			} else {
				hw_seq = readb_relaxed(
					priv->bbh + BCM6856_BBH_TX_SEQ + port_id);
				sw_cnt = priv->tx_seq[port_id];
				fp_cnt = readb_relaxed(
					priv->bbh + BCM6856_BBH_FP_TX_CNT + port_id);
			}
			out = (u8)((sw_cnt + fp_cnt) - hw_seq);

			hdr16 = bcm6856_be16_read(priv->bbh + BCM6856_BBH_TX_HDR_LEN16) &
				0x3fffU;
			if (hdr16 == 0 && out <= 6)
				break;
			if (i < 50)
				cpu_relax();
			else
				udelay(5);
		}

		if (i == 200) {
			bcm6856_tx_flush_doorbell_locked(priv);
			u64_stats_update_begin(&port->tx_stats.syncp);
			u64_stats_inc(&port->tx_stats.tx_errors);
			u64_stats_update_end(&port->tx_stats.syncp);
			spin_unlock(&priv->tx_lock);
			spin_unlock_bh(&priv->hw_lock);
			dev_kfree_skb_any(skb);
			return NETDEV_TX_OK;
		}

		ret = bcm6856_sbpm_alloc_chain(priv, len, 0, src,
					       &first_bn, &last_bn, &nblk);
		if (ret) {
			bcm6856_tx_flush_doorbell_locked(priv);
			u64_stats_update_begin(&port->tx_stats.syncp);
			u64_stats_inc(&port->tx_stats.tx_dropped);
			u64_stats_update_end(&port->tx_stats.syncp);
			spin_unlock(&priv->tx_lock);
			spin_unlock_bh(&priv->hw_lock);
			dev_kfree_skb_any(skb);
			return NETDEV_TX_OK;
		}

		/* Clear 32 B BBH TX header with explicit 32-bit MMIO writes. */
		for (i = 0; i < 32; i += 4)
			writel_relaxed(0, priv->bbh + BCM6856_BBH_TX_HDR + i);
		wmb();

		bcm6856_be32_write(0x40000000U | first_bn,
				   priv->bbh + BCM6856_BBH_TX_HDR + 0x0c);
		bcm6856_be32_write(tx_w2_sbpm_hi | last_bn,
				   priv->bbh + BCM6856_BBH_TX_HDR + 0x08);
		bcm6856_be32_write(tx_egress,
				   priv->bbh + BCM6856_BBH_TX_EGRESS);
		wmb();

		/* Commit non-zero length in word1 last, right before doorbell. */
		bcm6856_be32_write(0x80000000U | ((u32)nblk << 14) | (len & 0x3fffU),
				   priv->bbh + BCM6856_BBH_TX_HDR + 0x04);

		if (port->is_pon) {
			u8 hc = readb_relaxed(priv->bbh +
					      BCM6856_BBH_WAN_HOST_TX_CNT +
					      wan_tcont);
			writeb_relaxed((u8)(hc + 1U),
				       priv->bbh + BCM6856_BBH_WAN_HOST_TX_CNT +
				       wan_tcont);
		}
		priv->tx_seq[port_id]++;
		writeb_relaxed(priv->tx_seq[port_id],
			       priv->bbh + BCM6856_BBH_HOST_TX_CNT + port_id);
		priv->sbpm_tx_pkts++;
		priv->tx_doorbell_pending = 0;
		wmb();
		writel_relaxed(1, priv->xrdp + BCM6856_XRDP_QM_DOORBELL);
		wmb();
	}

	u64_stats_update_begin(&port->tx_stats.syncp);
	u64_stats_inc(&port->tx_stats.tx_packets);
	u64_stats_add(&port->tx_stats.tx_bytes, skb->len);
	u64_stats_update_end(&port->tx_stats.syncp);

	spin_unlock(&priv->tx_lock);
	spin_unlock_bh(&priv->hw_lock);

	dev_consume_skb_any(skb);
	return NETDEV_TX_OK;
}

static int bcm6856_ndo_set_mac_address(struct net_device *ndev, void *addr)
{
	struct bcm6856_port *port = netdev_priv(ndev);
	int ret;

	ret = eth_mac_addr(ndev, addr);
	if (ret)
		return ret;

	bcm6856_unimac_set_mac(port->priv, port->port_id, ndev->dev_addr);
	return 0;
}

static int bcm6856_ndo_change_mtu(struct net_device *ndev, int new_mtu)
{
	WRITE_ONCE(ndev->mtu, new_mtu);
	return 0;
}

static const u16 bcm6856_umac_mib_regs[BCM6856_MIB_CNT_NUM] = {
	[BCM6856_MIB_IDX_RX_PKT]   = BCM6856_MIB_RX_PKT,
	[BCM6856_MIB_IDX_RX_BYTES] = BCM6856_MIB_RX_BYTES,
	[BCM6856_MIB_IDX_RX_MCA]   = BCM6856_MIB_RX_MCA,
	[BCM6856_MIB_IDX_RX_BCA]   = BCM6856_MIB_RX_BCA,
	[BCM6856_MIB_IDX_RX_UC]    = BCM6856_MIB_RX_UC,
	[BCM6856_MIB_IDX_RX_POK]   = BCM6856_MIB_RX_POK,
	[BCM6856_MIB_IDX_RX_FCS]   = BCM6856_MIB_RX_FCS,
	[BCM6856_MIB_IDX_RX_PF]    = BCM6856_MIB_RX_PF,
	[BCM6856_MIB_IDX_RX_ALN]   = BCM6856_MIB_RX_ALN,
	[BCM6856_MIB_IDX_RX_OVR]   = BCM6856_MIB_RX_OVR,
	[BCM6856_MIB_IDX_RX_JBR]   = BCM6856_MIB_RX_JBR,
	[BCM6856_MIB_IDX_RX_MTUE]  = BCM6856_MIB_RX_MTUE,
	[BCM6856_MIB_IDX_TX_PKTS]  = BCM6856_MIB_TX_PKTS,
	[BCM6856_MIB_IDX_TX_BYTES] = BCM6856_MIB_TX_BYTES,
	[BCM6856_MIB_IDX_TX_MCA]   = BCM6856_MIB_TX_MCA,
	[BCM6856_MIB_IDX_TX_BCA]   = BCM6856_MIB_TX_BCA,
	[BCM6856_MIB_IDX_TX_UC]    = BCM6856_MIB_TX_UC,
	[BCM6856_MIB_IDX_TX_POK]   = BCM6856_MIB_TX_POK,
	[BCM6856_MIB_IDX_TX_FCS]   = BCM6856_MIB_TX_FCS,
	[BCM6856_MIB_IDX_TX_PF]    = BCM6856_MIB_TX_PF,
	[BCM6856_MIB_IDX_TX_OVR]   = BCM6856_MIB_TX_OVR,
	[BCM6856_MIB_IDX_TX_JBR]   = BCM6856_MIB_TX_JBR,
};

/*
 * Sample 32-bit hardware UNIMAC MIB registers into 64-bit monotonic shadows.
 * Safe in atomic/softirq context (ndo_get_stats64) and periodic 2s mib_work
 * (at 2.5 Gbps line rate, a 32-bit byte counter wraps every ~13.7 s).
 */
static void bcm6856_port_sync_mib(struct bcm6856_port *port, bool reset_base,
				  u64 out_acc[BCM6856_MIB_CNT_NUM])
{
	struct bcm6856_xrdp_priv *priv = port->priv;
	void __iomem *mib;
	unsigned long flags;
	int i;

	if (!priv || !priv->xrdp || port->is_pon ||
	    port->port_id >= BCM6856_MAX_LAN_PORTS) {
		if (out_acc)
			memset(out_acc, 0, sizeof(u64) * BCM6856_MIB_CNT_NUM);
		return;
	}

	mib = bcm6856_umac_mib(priv, port->port_id);
	spin_lock_irqsave(&port->mib_lock, flags);
	for (i = 0; i < BCM6856_MIB_CNT_NUM; i++) {
		u32 raw = readl_relaxed(mib + bcm6856_umac_mib_regs[i]);

		if (!port->mib_inited || reset_base) {
			port->mib_last[i] = raw;
			port->mib_acc[i] = 0;
		} else {
			u32 delta = raw - port->mib_last[i];

			port->mib_last[i] = raw;
			port->mib_acc[i] += (u64)delta;
		}
		if (out_acc)
			out_acc[i] = port->mib_acc[i];
	}
	port->mib_inited = true;
	spin_unlock_irqrestore(&port->mib_lock, flags);
}

static void bcm6856_mib_work_fn(struct work_struct *work)
{
	struct bcm6856_xrdp_priv *priv =
		container_of(work, struct bcm6856_xrdp_priv, mib_work.work);
	int i;

	if (READ_ONCE(priv->stopping))
		return;

	for (i = 0; i < BCM6856_MAX_PORTS; i++) {
		struct bcm6856_port *port = priv->ports[i];

		if (!port)
			continue;
		if (port->is_pon)
			bcm6856_pon_sample_bbh_counters(priv, NULL);
		else
			bcm6856_port_sync_mib(port, false, NULL);
	}

	if (!READ_ONCE(priv->stopping))
		schedule_delayed_work(&priv->mib_work, 2 * HZ);
}

static void bcm6856_ndo_get_stats64(struct net_device *ndev,
				    struct rtnl_link_stats64 *storage)
{
	struct bcm6856_port *port = netdev_priv(ndev);
	struct bcm6856_xrdp_priv *priv = port->priv;
	unsigned int start;
	u64 sw_rx_pkts, sw_rx_bytes, sw_rx_drop, sw_rx_err;
	u64 sw_tx_pkts, sw_tx_bytes, sw_tx_drop, sw_tx_err;
	u64 q1_pkts, q1_bytes, q1_drop, q1_err;

	do {
		start = u64_stats_fetch_begin(&port->rx_stats.syncp);
		sw_rx_pkts = u64_stats_read(&port->rx_stats.rx_packets);
		sw_rx_bytes = u64_stats_read(&port->rx_stats.rx_bytes);
		sw_rx_drop = u64_stats_read(&port->rx_stats.rx_dropped);
		sw_rx_err = u64_stats_read(&port->rx_stats.rx_errors);
	} while (u64_stats_fetch_retry(&port->rx_stats.syncp, start));

	do {
		start = u64_stats_fetch_begin(&port->tx_stats.syncp);
		sw_tx_pkts = u64_stats_read(&port->tx_stats.tx_packets);
		sw_tx_bytes = u64_stats_read(&port->tx_stats.tx_bytes);
		sw_tx_drop = u64_stats_read(&port->tx_stats.tx_dropped);
		sw_tx_err = u64_stats_read(&port->tx_stats.tx_errors);
	} while (u64_stats_fetch_retry(&port->tx_stats.syncp, start));

	do {
		start = u64_stats_fetch_begin(&port->rx_q1_stats.syncp);
		q1_pkts = u64_stats_read(&port->rx_q1_stats.rx_packets);
		q1_bytes = u64_stats_read(&port->rx_q1_stats.rx_bytes);
		q1_drop = u64_stats_read(&port->rx_q1_stats.rx_dropped);
		q1_err = u64_stats_read(&port->rx_q1_stats.rx_errors);
	} while (u64_stats_fetch_retry(&port->rx_q1_stats.syncp, start));

	sw_rx_pkts += q1_pkts;
	sw_rx_bytes += q1_bytes;
	sw_rx_drop += q1_drop;
	sw_rx_err += q1_err;

	if (port->is_pon) {
		struct bcm6856_pon_bbh_cnts c;
		u64 off_rx_pkts, off_rx_bytes;

		bcm6856_pon_sample_bbh_counters(priv, &c);
		do {
			start = u64_stats_fetch_begin(&port->pon_offload_rx_stats.syncp);
			off_rx_pkts = u64_stats_read(&port->pon_offload_rx_stats.rx_packets);
			off_rx_bytes = u64_stats_read(&port->pon_offload_rx_stats.rx_bytes);
		} while (u64_stats_fetch_retry(&port->pon_offload_rx_stats.syncp, start));

		storage->rx_packets = max_t(u64, c.rx_inpkt, sw_rx_pkts + off_rx_pkts);
		storage->rx_bytes = sw_rx_bytes + off_rx_bytes;
		storage->rx_crc_errors = c.rx_crcerror;
		storage->rx_length_errors = c.rx_tooshort + c.rx_toolong + c.rx_runterror;
		storage->rx_errors = c.rx_tooshort + c.rx_toolong + c.rx_crcerror +
				     c.rx_encrypterror + c.rx_epontyperror +
				     c.rx_runterror + sw_rx_err;
		storage->rx_dropped = c.rx_dispcong + c.rx_nosbpmsbn +
				      c.rx_nosdmacd + sw_rx_drop;
		storage->tx_packets = max_t(u64, c.tx_ddrpkt + c.tx_srampkt, sw_tx_pkts);
		storage->tx_bytes = max_t(u64, c.tx_ddrbyte + c.tx_srambyte, sw_tx_bytes);
		storage->tx_dropped = c.tx_pddrop + c.tx_flushpkts + c.tx_lenerr + sw_tx_drop;
		storage->tx_errors = c.tx_lenerr + sw_tx_err;
		return;
	}

	/*
	 * Physical Ethernet ports (eth0..eth3): report 64-bit hardware UNIMAC
	 * MIB totals so both Linux CPU traffic AND wire-speed XRDP Runner
	 * (NATC L3 / HASH L2 / M2U) hardware-offloaded traffic are counted
	 * accurately in /proc/net/dev, ip -s link, LuCI Port Status, and
	 * LuCI Realtime Traffic graphs.
	 */
	if (priv && priv->xrdp) {
		u64 mib[BCM6856_MIB_CNT_NUM];

		bcm6856_port_sync_mib(port, false, mib);
		storage->rx_packets = mib[BCM6856_MIB_IDX_RX_PKT];
		storage->rx_bytes = mib[BCM6856_MIB_IDX_RX_BYTES];
		storage->multicast = mib[BCM6856_MIB_IDX_RX_MCA];
		storage->rx_crc_errors = mib[BCM6856_MIB_IDX_RX_FCS];
		storage->rx_frame_errors = mib[BCM6856_MIB_IDX_RX_ALN];
		storage->rx_length_errors = mib[BCM6856_MIB_IDX_RX_MTUE] +
					    mib[BCM6856_MIB_IDX_RX_OVR] +
					    mib[BCM6856_MIB_IDX_RX_JBR];
		storage->rx_errors = storage->rx_crc_errors +
				     storage->rx_frame_errors +
				     storage->rx_length_errors + sw_rx_err;
		storage->rx_dropped = sw_rx_drop;

		storage->tx_packets = mib[BCM6856_MIB_IDX_TX_PKTS];
		storage->tx_bytes = mib[BCM6856_MIB_IDX_TX_BYTES];
		storage->tx_errors = mib[BCM6856_MIB_IDX_TX_FCS] +
				     mib[BCM6856_MIB_IDX_TX_OVR] +
				     mib[BCM6856_MIB_IDX_TX_JBR] + sw_tx_err;
		storage->tx_dropped = sw_tx_drop;
		return;
	}

	storage->rx_packets = sw_rx_pkts;
	storage->rx_bytes = sw_rx_bytes;
	storage->rx_dropped = sw_rx_drop;
	storage->rx_errors = sw_rx_err;
	storage->tx_packets = sw_tx_pkts;
	storage->tx_bytes = sw_tx_bytes;
	storage->tx_dropped = sw_tx_drop;
	storage->tx_errors = sw_tx_err;
}

static int bcm6856_ndo_setup_tc(struct net_device *ndev,
				enum tc_setup_type type, void *type_data)
{
	struct bcm6856_port *port = netdev_priv(ndev);
	const struct bcm6856_rnr_offload_ops *ops;
	struct module *owner = NULL;
	int (*setup_tc)(struct net_device *ndev, u8 port_id,
			enum tc_setup_type type, void *type_data);
	int ret;

	if (type != TC_SETUP_FT && type != TC_SETUP_CLSFLOWER)
		return -EOPNOTSUPP;

	mutex_lock(&bcm6856_offload_lock);
	ops = rcu_dereference_protected(bcm6856_offload_ops,
					lockdep_is_held(&bcm6856_offload_lock));
	if (!ops || !ops->setup_tc) {
		mutex_unlock(&bcm6856_offload_lock);
		return -EOPNOTSUPP;
	}
	owner = ops->owner;
	if (owner && !try_module_get(owner)) {
		mutex_unlock(&bcm6856_offload_lock);
		return -ENODEV;
	}
	setup_tc = ops->setup_tc;
	mutex_unlock(&bcm6856_offload_lock);

	ret = setup_tc(ndev, (u8)port->port_id, type, type_data);
	if (owner)
		module_put(owner);
	return ret;
}

static int bcm6856_ndo_eth_ioctl(struct net_device *ndev, struct ifreq *ifr,
				 int cmd)
{
	struct bcm6856_port *port = netdev_priv(ndev);

	if (port->is_pon)
		return -EOPNOTSUPP;
	return phy_do_ioctl_running(ndev, ifr, cmd);
}

static const struct net_device_ops bcm6856_netdev_ops = {
	.ndo_open		= bcm6856_ndo_open,
	.ndo_stop		= bcm6856_ndo_stop,
	.ndo_start_xmit		= bcm6856_ndo_start_xmit,
	.ndo_set_mac_address	= bcm6856_ndo_set_mac_address,
	.ndo_validate_addr	= eth_validate_addr,
	.ndo_eth_ioctl		= bcm6856_ndo_eth_ioctl,
	.ndo_change_mtu		= bcm6856_ndo_change_mtu,
	.ndo_get_stats64	= bcm6856_ndo_get_stats64,
	.ndo_setup_tc		= bcm6856_ndo_setup_tc,
};

/* ------------------------------------------------------------------
 * Offload registration API (used by loadable bcm6856_natc.ko)
 * ------------------------------------------------------------------ */

static int bcm6856_do_register_offload(const struct bcm6856_rnr_offload_ops *ops)
{
	const struct bcm6856_rnr_offload_ops *cur;
	int ret = 0;

	if (!ops || !ops->setup_tc)
		return -EINVAL;

	mutex_lock(&bcm6856_offload_lock);
	cur = rcu_dereference_protected(bcm6856_offload_ops,
					lockdep_is_held(&bcm6856_offload_lock));
	if (cur && cur != ops)
		ret = -EBUSY;
	else
		rcu_assign_pointer(bcm6856_offload_ops, ops);
	mutex_unlock(&bcm6856_offload_lock);
	return ret;
}

static void bcm6856_do_unregister_offload(const struct bcm6856_rnr_offload_ops *ops)
{
	const struct bcm6856_rnr_offload_ops *cur;
	bool removed = false;

	mutex_lock(&bcm6856_offload_lock);
	cur = rcu_dereference_protected(bcm6856_offload_ops,
					lockdep_is_held(&bcm6856_offload_lock));
	if (cur == ops) {
		WRITE_ONCE(bcm6856_policer_mask, 0U);
		RCU_INIT_POINTER(bcm6856_offload_ops, NULL);
		removed = true;
	}
	mutex_unlock(&bcm6856_offload_lock);
	if (removed) {
		struct bcm6856_xrdp_priv *priv;
		u32 i;

		bcm6856_xrdp_set_dispatch_mask(0U);
		bcm6856_xrdp_set_tx_core(false, NULL, NULL);
		bcm6856_xrdp_set_rx_dma_core(false, NULL, NULL, NULL, 0);
		bcm6856_xrdp_set_rx_rss_core(false, NULL, NULL, NULL, 0);
		bcm6856_xrdp_set_dpi_core(false, NULL, NULL, NULL, 0);

		/* Release any leaked dynamic SMAC/ENCAP slots after offload teardown */
		mutex_lock(&bcm6856_offload_lock);
		priv = g_bcm6856_xrdp_priv;
		if (priv) {
			spin_lock_bh(&priv->hw_lock);
			for (i = 0; i < BCM6856_BBH_SMAC_SLOTS; i++) {
				priv->smac_refcnt[i] = 0;
				if (!(priv->active_port_mask & BIT(i)) &&
				    (priv->smac_valid_mask & BIT(i))) {
					priv->smac_valid_mask &= ~BIT(i);
					memset(priv->smac_tbl[i], 0, ETH_ALEN);
					if (priv->bbh) {
						void __iomem *dst = priv->bbh +
							BCM6856_BBH_PORT_SMAC_TBL + i * 8U;
						writel_relaxed(0U, dst);
						writel_relaxed(0U, dst + 4U);
					}
				}
			}
			for (i = 0; i < BCM6856_BBH_ENCAP_SLOTS; i++) {
				priv->encap_refcnt[i] = 0;
				priv->encap_tbl[i] = 0;
				if ((priv->encap_valid_mask & BIT(i)) && priv->bbh)
					writel_relaxed(0U, priv->bbh +
						       BCM6856_BBH_ENCAP_TBL + i * 4U);
			}
			priv->encap_valid_mask = 0;
			wmb();
			spin_unlock_bh(&priv->hw_lock);
		}
		mutex_unlock(&bcm6856_offload_lock);

		synchronize_rcu();
	}
}

static void bcm6856_do_set_policer_mask(u32 mask)
{
	WRITE_ONCE(bcm6856_policer_mask, mask);
}

static int bcm6856_do_netdev_port_id(struct net_device *ndev, u8 *port_id)
{
	struct net_device *cur = ndev;
	struct bcm6856_port *port;
	int depth;

	/* Unwrap 802.1Q/802.1ad VLAN sub-interfaces (e.g. pon0.xx, ethX.yy) */
	for (depth = 0; depth < 4 && cur && is_vlan_dev(cur); depth++)
		cur = vlan_dev_real_dev(cur);

	if (!cur || cur->netdev_ops != &bcm6856_netdev_ops)
		return -ENODEV;

	port = netdev_priv(cur);
	if (port_id)
		*port_id = (u8)port->port_id;
	return 0;
}

static int bcm6856_do_alloc_smac_idx(const u8 *mac, u8 *idx_out)
{
	struct bcm6856_xrdp_priv *priv;
	u8 i, free_slot = 0xff;

	if (!mac || !idx_out)
		return -EINVAL;

	mutex_lock(&bcm6856_offload_lock);
	priv = g_bcm6856_xrdp_priv;
	if (!priv) {
		mutex_unlock(&bcm6856_offload_lock);
		return -ENODEV;
	}

	spin_lock_bh(&priv->hw_lock);
	for (i = 0; i < BCM6856_BBH_SMAC_SLOTS; i++) {
		if ((priv->smac_valid_mask & BIT(i)) &&
		    ether_addr_equal(priv->smac_tbl[i], mac)) {
			if (priv->smac_refcnt[i] == U32_MAX) {
				spin_unlock_bh(&priv->hw_lock);
				mutex_unlock(&bcm6856_offload_lock);
				return -EOVERFLOW;
			}
			priv->smac_refcnt[i]++;
			*idx_out = i;
			spin_unlock_bh(&priv->hw_lock);
			mutex_unlock(&bcm6856_offload_lock);
			return 0;
		}
		if (!(priv->active_port_mask & BIT(i)) &&
		    !(priv->smac_valid_mask & BIT(i)) &&
		    free_slot == 0xff)
			free_slot = i;
	}
	if (free_slot == 0xff) {
		spin_unlock_bh(&priv->hw_lock);
		mutex_unlock(&bcm6856_offload_lock);
		return -ENOSPC;
	}

	bcm6856_write_smac_slot_locked(priv, free_slot, mac);
	priv->smac_refcnt[free_slot] = 1;
	*idx_out = free_slot;
	spin_unlock_bh(&priv->hw_lock);
	mutex_unlock(&bcm6856_offload_lock);
	return 0;
}

static void bcm6856_do_free_smac_idx(u8 idx)
{
	struct bcm6856_xrdp_priv *priv;

	if (idx >= BCM6856_BBH_SMAC_SLOTS)
		return;

	mutex_lock(&bcm6856_offload_lock);
	priv = g_bcm6856_xrdp_priv;
	if (!priv) {
		mutex_unlock(&bcm6856_offload_lock);
		return;
	}

	spin_lock_bh(&priv->hw_lock);
	if (priv->smac_refcnt[idx] > 0)
		priv->smac_refcnt[idx]--;
	if (priv->smac_refcnt[idx] == 0 &&
	    !(priv->active_port_mask & BIT(idx)) &&
	    (priv->smac_valid_mask & BIT(idx))) {
		priv->smac_valid_mask &= ~BIT(idx);
		memset(priv->smac_tbl[idx], 0, ETH_ALEN);
		if (priv->bbh) {
			void __iomem *dst = priv->bbh + BCM6856_BBH_PORT_SMAC_TBL +
					    (u32)idx * 8U;

			writel_relaxed(0U, dst);
			writel_relaxed(0U, dst + 4U);
			wmb();
		}
	}
	spin_unlock_bh(&priv->hw_lock);
	mutex_unlock(&bcm6856_offload_lock);
}

static int bcm6856_do_alloc_encap_idx(u16 vlan_id, u16 pppoe_sid, u8 *idx_out)
{
	struct bcm6856_xrdp_priv *priv;
	u32 val = (((u32)(vlan_id & 0x0fffU)) << 16) | (u32)pppoe_sid;
	u8 i, free_slot = 0xff;

	if (!idx_out)
		return -EINVAL;

	mutex_lock(&bcm6856_offload_lock);
	priv = g_bcm6856_xrdp_priv;
	if (!priv || !priv->bbh) {
		mutex_unlock(&bcm6856_offload_lock);
		return -ENODEV;
	}

	spin_lock_bh(&priv->hw_lock);
	for (i = 0; i < BCM6856_BBH_ENCAP_SLOTS; i++) {
		if ((priv->encap_valid_mask & BIT(i)) &&
		    priv->encap_tbl[i] == val) {
			if (priv->encap_refcnt[i] == U32_MAX) {
				spin_unlock_bh(&priv->hw_lock);
				mutex_unlock(&bcm6856_offload_lock);
				return -EOVERFLOW;
			}
			priv->encap_refcnt[i]++;
			*idx_out = i;
			spin_unlock_bh(&priv->hw_lock);
			mutex_unlock(&bcm6856_offload_lock);
			return 0;
		}
		if (!(priv->encap_valid_mask & BIT(i)) && free_slot == 0xff)
			free_slot = i;
	}
	if (free_slot == 0xff) {
		spin_unlock_bh(&priv->hw_lock);
		mutex_unlock(&bcm6856_offload_lock);
		return -ENOSPC;
	}

	priv->encap_tbl[free_slot] = val;
	priv->encap_valid_mask |= BIT(free_slot);
	priv->encap_refcnt[free_slot] = 1;
	bcm6856_be32_write(val, priv->bbh + BCM6856_BBH_ENCAP_TBL +
			   (u32)free_slot * 4U);
	wmb();
	*idx_out = free_slot;
	spin_unlock_bh(&priv->hw_lock);
	mutex_unlock(&bcm6856_offload_lock);
	return 0;
}

static void bcm6856_do_free_encap_idx(u8 idx)
{
	struct bcm6856_xrdp_priv *priv;

	if (idx >= BCM6856_BBH_ENCAP_SLOTS)
		return;

	mutex_lock(&bcm6856_offload_lock);
	priv = g_bcm6856_xrdp_priv;
	if (!priv) {
		mutex_unlock(&bcm6856_offload_lock);
		return;
	}

	spin_lock_bh(&priv->hw_lock);
	if (priv->encap_refcnt[idx] > 0)
		priv->encap_refcnt[idx]--;
	if (priv->encap_refcnt[idx] == 0 &&
	    (priv->encap_valid_mask & BIT(idx))) {
		priv->encap_valid_mask &= ~BIT(idx);
		priv->encap_tbl[idx] = 0;
		if (priv->bbh) {
			writel_relaxed(0U, priv->bbh + BCM6856_BBH_ENCAP_TBL +
				       (u32)idx * 4U);
			wmb();
		}
	}
	spin_unlock_bh(&priv->hw_lock);
	mutex_unlock(&bcm6856_offload_lock);
}

static int bcm6856_do_set_fastpath(bool enable)
{
	struct bcm6856_xrdp_priv *priv;
	int ret;

	mutex_lock(&bcm6856_offload_lock);
	priv = g_bcm6856_xrdp_priv;
	if (!priv) {
		mutex_unlock(&bcm6856_offload_lock);
		return -ENODEV;
	}
	ret = bcm6856_xrdp_load_rnr_fw_name(priv,
					    enable ? BCM6856_RNR_FW_FASTPATH :
						     BCM6856_RNR_FW_NAME,
					    enable);
	mutex_unlock(&bcm6856_offload_lock);
	return ret;
}

static phys_addr_t bcm6856_do_get_fpm_phys(void)
{
	struct bcm6856_xrdp_priv *priv;
	phys_addr_t phys = 0;

	mutex_lock(&bcm6856_offload_lock);
	priv = g_bcm6856_xrdp_priv;
	if (priv && priv->fpm_tx_ready)
		phys = priv->fpm_phys;
	mutex_unlock(&bcm6856_offload_lock);
	return phys;
}

static void bcm6856_do_set_dispatch_mask(u32 mask)
{
	struct bcm6856_xrdp_priv *priv;
	u32 newly_on;

	mutex_lock(&bcm6856_offload_lock);
	priv = g_bcm6856_xrdp_priv;
	if (!priv || !priv->bbh) {
		mutex_unlock(&bcm6856_offload_lock);
		return;
	}
	spin_lock_bh(&priv->hw_lock);
	newly_on = mask & ~priv->fp_dispatch_mask;
	if (newly_on & BIT(1)) {
		writel_relaxed(0U, priv->bbh + 0x1110U);
		writel_relaxed(0U, priv->bbh + 0x1114U);
		writel_relaxed(0U, priv->bbh + 0x1118U);
		writel_relaxed(0U, priv->bbh + 0x111cU);
	}
	if (newly_on & BIT(3))
		bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_TAP_C3_TAIL);
	if (newly_on & BIT(4))
		bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_TAP_C4_TAIL);
	if (newly_on & BIT(5))
		bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_TAP_C5_TAIL);
	if (newly_on & BIT(6))
		bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_TAP_C6_TAIL);
	if (newly_on & BIT(7)) {
		bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_TAP_C7_TAIL);
		bcm6856_be32_write(2U, priv->bbh + BCM6856_BBH_RX_IRQ1_ITR_VAL);
	}
	priv->fp_dispatch_mask = mask;
	bcm6856_be32_write(mask, priv->bbh + BCM6856_BBH_FP_DISPATCH_MASK);
	wmb();
	spin_unlock_bh(&priv->hw_lock);
	mutex_unlock(&bcm6856_offload_lock);
}

static void bcm6856_do_sync_host_tx_cnt(u8 out_cnt[7])
{
	struct bcm6856_xrdp_priv *priv;
	u32 i;

	mutex_lock(&bcm6856_offload_lock);
	priv = g_bcm6856_xrdp_priv;
	if (priv && priv->bbh) {
		spin_lock_bh(&priv->tx_lock);
		for (i = 0; i < BCM6856_MAX_PORTS; i++)
			out_cnt[i] = readb_relaxed(priv->bbh + BCM6856_BBH_HOST_TX_CNT + i);
		spin_unlock_bh(&priv->tx_lock);
	}
	mutex_unlock(&bcm6856_offload_lock);
}

static void bcm6856_do_pktgen_tx_quiesce(bool quiesce)
{
	struct bcm6856_xrdp_priv *priv;
	u32 i, s, wait;

	mutex_lock(&bcm6856_offload_lock);
	priv = g_bcm6856_xrdp_priv;
	if (!priv) {
		mutex_unlock(&bcm6856_offload_lock);
		return;
	}

	if (quiesce) {
		spin_lock_bh(&priv->tx_lock);
		WRITE_ONCE(priv->tx_pktgen_quiesced, true);
		spin_unlock_bh(&priv->tx_lock);

		for (i = 0; i < BCM6856_MAX_PORTS; i++) {
			if (priv->ports[i] && priv->ports[i]->ndev) {
				netif_stop_queue(priv->ports[i]->ndev);
				netif_tx_lock_bh(priv->ports[i]->ndev);
				netif_tx_unlock_bh(priv->ports[i]->ndev);
			}
		}

		/* Drain any queued Core 0 Thread 1 HOST_TX_RING frames */
		if (priv->tx_ring_active && priv->bbh && priv->xrdp) {
			wmb();
			writel_relaxed(1U, priv->xrdp + BCM6856_XRDP_QM_DOORBELL);
			wmb();
			for (wait = 0; wait < 500U; wait++) {
				bool busy = false;

				for (s = 0; s < BCM6856_BBH_HOST_TX_ENTRIES; s++) {
					void __iomem *sl = priv->bbh +
							   BCM6856_BBH_HOST_TX_RING +
							   (s << 4);
					if (bcm6856_be32_read(sl + 0x00U) != 0U) {
						busy = true;
						break;
					}
				}
				if (!busy)
					break;
				if ((wait & 15U) == 15U)
					writel_relaxed(1U, priv->xrdp +
						       BCM6856_XRDP_QM_DOORBELL);
				udelay(10);
			}
		}
	} else {
		spin_lock_bh(&priv->tx_lock);
		WRITE_ONCE(priv->tx_pktgen_quiesced, false);
		spin_unlock_bh(&priv->tx_lock);

		for (i = 0; i < BCM6856_MAX_PORTS; i++) {
			if (priv->ports[i] && priv->ports[i]->ndev &&
			    READ_ONCE(priv->ports[i]->opened))
				netif_wake_queue(priv->ports[i]->ndev);
		}
	}
	mutex_unlock(&bcm6856_offload_lock);
}

static void bcm6856_do_resync_host_tx_cnt(u8 out_cnt[7])
{
	struct bcm6856_xrdp_priv *priv;
	u8 prev_hw[BCM6856_MAX_LAN_PORTS] = {};
	u32 i, wait;

	mutex_lock(&bcm6856_offload_lock);
	priv = g_bcm6856_xrdp_priv;
	if (priv && priv->bbh) {
		/* Wait briefly for the final <=5 in-flight BBH_TX_LAN frames to clear MAC */
		for (i = 0; i < BCM6856_MAX_LAN_PORTS; i++)
			prev_hw[i] = readb_relaxed(priv->bbh + BCM6856_BBH_TX_SEQ + i);
		for (wait = 0; wait < 20U; wait++) {
			bool moved = false;

			udelay(50);
			for (i = 0; i < BCM6856_MAX_LAN_PORTS; i++) {
				u8 cur = readb_relaxed(priv->bbh + BCM6856_BBH_TX_SEQ + i);

				if (cur != prev_hw[i]) {
					prev_hw[i] = cur;
					moved = true;
				}
			}
			if (!moved)
				break;
		}

		spin_lock_bh(&priv->tx_lock);
		for (i = 0; i < BCM6856_MAX_LAN_PORTS; i++) {
			u8 hw = readb_relaxed(priv->bbh + BCM6856_BBH_TX_SEQ + i);
			u8 fp = readb_relaxed(priv->bbh + BCM6856_BBH_FP_TX_CNT + i);
			u8 cnt = (u8)(hw - fp);

			priv->tx_seq[i] = cnt;
			writeb_relaxed(cnt, priv->bbh + BCM6856_BBH_HOST_TX_CNT + i);
			if (out_cnt)
				out_cnt[i] = cnt;
		}
		if (priv->pon_configured) {
			u8 tc = priv->pon_def_tcont;
			u8 hw = readb_relaxed(priv->bbh + BCM6856_BBH_WAN_TX_SEQ + tc);
			u8 fp = readb_relaxed(priv->bbh + BCM6856_BBH_WAN_FP_TX_CNT + tc);
			u8 cnt = (u8)(hw - fp);

			priv->tx_seq[BCM6856_PORT_PON] = cnt;
			writeb_relaxed(cnt, priv->bbh + BCM6856_BBH_HOST_TX_CNT +
				       BCM6856_PORT_PON);
			if (out_cnt)
				out_cnt[BCM6856_PORT_PON] = cnt;
		} else if (out_cnt) {
			out_cnt[BCM6856_PORT_PON] = 0;
		}
		wmb();
		spin_unlock_bh(&priv->tx_lock);
	}
	mutex_unlock(&bcm6856_offload_lock);
}

/* Caller must hold priv->tx_lock */
static inline void bcm6856_pon_tx_cfg_writeb_locked(struct bcm6856_xrdp_priv *priv,
						    u32 off, u8 val)
{
	writeb_relaxed(val, priv->bbh + BCM6856_BBH_PON_TX_CFG + off);
	if (priv->tx_core1_active && priv->tx_c1_mem)
		writeb_relaxed(val, priv->tx_c1_mem + BCM6856_C1_PON_CFG + off);
}

static void bcm6856_pon_sync_c1_cfg_locked(struct bcm6856_xrdp_priv *priv)
{
	u32 i;

	if (!priv->bbh || !priv->tx_c1_mem)
		return;
	for (i = 0; i < 16U; i += 4U)
		writel_relaxed(readl_relaxed(priv->bbh + BCM6856_BBH_PON_TX_CFG + i),
			       priv->tx_c1_mem + BCM6856_C1_PON_CFG + i);
	if (priv->pon_configured) {
		for (i = 0; i < 48U; i += 4U) {
			writel_relaxed(readl_relaxed(priv->bbh + BCM6856_BBH_WAN_TX_SEQ + i),
				       priv->tx_c1_mem + BCM6856_C1_WAN_SEQ + i);
			writel_relaxed(readl_relaxed(priv->bbh + BCM6856_BBH_WAN_HOST_TX_CNT + i),
				       priv->tx_c1_mem + BCM6856_C1_WAN_HOST_CNT + i);
			writel_relaxed(readl_relaxed(priv->bbh + BCM6856_BBH_WAN_FP_TX_CNT + i),
				       priv->tx_c1_mem + BCM6856_C1_WAN_FP_CNT + i);
		}
	}
	wmb();
}

static int bcm6856_do_set_tx_core(bool enable, void __iomem *c1_mem,
				  void __iomem *c1_wakeup)
{
	struct bcm6856_xrdp_priv *priv;
	u32 i;

	mutex_lock(&bcm6856_offload_lock);
	priv = g_bcm6856_xrdp_priv;
	if (!priv) {
		mutex_unlock(&bcm6856_offload_lock);
		return -ENODEV;
	}
	spin_lock_bh(&priv->tx_lock);
	if (enable) {
		if (!c1_mem || !c1_wakeup) {
			spin_unlock_bh(&priv->tx_lock);
			mutex_unlock(&bcm6856_offload_lock);
			return -EINVAL;
		}
		priv->tx_c1_mem = c1_mem;
		priv->tx_c1_wakeup = c1_wakeup;
		/* Clear all 8 queues (Q0..Q7, 0x0800..0x17ff) before host TX starts */
		for (i = 0; i < BCM6856_TX_C1_NUM_QUEUES * 32U * 16U; i += 4U)
			writel_relaxed(0U, (u8 __iomem *)c1_mem + 0x0800U + i);
		memset(priv->tx_c1_prod, 0, sizeof(priv->tx_c1_prod));
		priv->tx_c1_red_cons = 0;
		priv->tx_doorbell_pending = 0;
		bcm6856_pon_sync_c1_cfg_locked(priv);
		WRITE_ONCE(priv->tx_core1_active, true);
	} else {
		WRITE_ONCE(priv->tx_core1_active, false);
		if (priv->tx_c1_mem && priv->tx_c1_wakeup) {
			u32 q, s, wait;

			/* Flush any batched xmit_more doorbell and wait for Core 1 to drain */
			wmb();
			writel_relaxed(0U, priv->tx_c1_wakeup);
			wmb();
			for (wait = 0; wait < 200U; wait++) {
				bool busy = false;

				bcm6856_tx_c1_drain_red_locked(priv);
				for (q = 0; q < BCM6856_TX_C1_NUM_QUEUES && !busy; q++) {
					for (s = 0; s < 32U; s++) {
						void __iomem *sl = priv->tx_c1_mem + 0x0800U +
								   (q << 9) + (s << 4);
						if (bcm6856_be32_read(sl + 0x00U) != 0U) {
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
			bcm6856_tx_c1_drain_red_locked(priv);
			/*
			 * Do NOT free stranded TX_Q FPM tokens here while Core 1 is still
			 * running — caller halts Core 1 first and then calls
			 * bcm6856_xrdp_reclaim_tx_core(c1_mem) to avoid FPM double-free!
			 */
		}
		priv->tx_c1_mem = NULL;
		priv->tx_c1_wakeup = NULL;
		priv->tx_doorbell_pending = 0;
		for (i = 0; i < BCM6856_MAX_PORTS; i++)
			priv->tx_seq[i] = readb_relaxed(priv->bbh + BCM6856_BBH_HOST_TX_CNT + i);
	}
	spin_unlock_bh(&priv->tx_lock);
	mutex_unlock(&bcm6856_offload_lock);
	return 0;
}

/*
 * Must be called ONLY AFTER Core 1 has been halted (GLOBAL_CTRL EN=0) so Core 1
 * can never concurrently submit an FPM token or SBPM chain that Linux frees.
 */
static void bcm6856_do_reclaim_tx_core(void __iomem *c1_mem)
{
	struct bcm6856_xrdp_priv *priv;
	u32 q, s, p, i;

	if (!c1_mem)
		return;

	mutex_lock(&bcm6856_offload_lock);
	priv = g_bcm6856_xrdp_priv;
	if (!priv) {
		mutex_unlock(&bcm6856_offload_lock);
		return;
	}

	spin_lock_bh(&priv->hw_lock);
	spin_lock(&priv->tx_lock);

	/* 1. Drain any remaining RED-dropped FPM tokens across all 32 slots */
	if (priv->fpm_tx_ready && priv->fpm) {
		for (s = 0; s < 32U; s++) {
			void __iomem *e = c1_mem + 0x0600U + (s << 3);
			u32 w0 = bcm6856_be32_read(e + 0x00U);

			if (w0 & BIT(31)) {
				u32 len = bcm6856_be32_read(e + 0x04U);

				writel_relaxed(0U, e + 0x00U);
				bcm6856_fpm_free_token(priv, w0 & 0xffffU,
						       len ? len : 64U);
			}
		}
	}

	/* 2. Free any stranded Host TX Q0..Q7 FPM/SBPM descriptors */
	for (q = 0; q < BCM6856_TX_C1_NUM_QUEUES; q++) {
		for (s = 0; s < 32U; s++) {
			void __iomem *sl = c1_mem + 0x0800U + (q << 9) + (s << 4);
			u32 w1 = bcm6856_be32_read(sl + 0x00U);

			if (w1 != 0U) {
				u32 w3 = bcm6856_be32_read(sl + 0x0cU);

				writel_relaxed(0U, sl + 0x00U);
				if (w3 & BIT(30)) {
					u16 bn0 = w3 & BCM6856_SBPM_BN_MASK;

					if (bn0 < BCM6856_SBPM_NULL)
						bcm6856_sbpm_free(priv, bn0);
				} else if (priv->fpm_tx_ready && priv->fpm) {
					u32 len = w1 & 0x3fffU;

					bcm6856_fpm_free_token(priv, w3 & 0xffffU,
							       len ? len : 64U);
				}
			}
		}
	}

	/* 3. Free any stranded Core 0 -> Core 1 fastpath SBPM chains in FP_C1_TXQ */
	for (p = 0; p < BCM6856_MAX_PORTS; p++) {
		for (s = 0; s < 64U; s++) {
			void __iomem *sl = c1_mem + 0x2000U + (p << 10) + (s << 4);
			u32 w1 = bcm6856_be32_read(sl + 0x0cU);

			if (w1 != 0U) {
				u32 w3 = bcm6856_be32_read(sl + 0x04U);
				u16 bn0 = w3 & BCM6856_SBPM_BN_MASK;

				writel_relaxed(0U, sl + 0x00U);
				writel_relaxed(0U, sl + 0x04U);
				writel_relaxed(0U, sl + 0x0cU);
				if ((w3 & BIT(30)) && bn0 < BCM6856_SBPM_NULL)
					bcm6856_sbpm_free(priv, bn0);
			}
		}
	}

	/* 4. Wait briefly for <=5 in-flight BBH_TX frames, then free FP_C1_FREE_RING */
	udelay(100);
	for (p = 0; p < BCM6856_MAX_PORTS; p++) {
		u8 head = readb_relaxed(c1_mem + 0x0110U + p);
		u8 tail = readb_relaxed(c1_mem + 0x0118U + p);
		u32 n = 0;

		while (head != tail && n < BCM6856_BBH_FP_FREE_SLOTS) {
			u32 off = 0x0200U + (p << 5) + ((u32)(head & 7U) << 2);
			u32 entry = bcm6856_be32_read(c1_mem + off);
			u16 bn0 = entry & BCM6856_SBPM_BN_MASK;

			if (bn0 < BCM6856_SBPM_NULL)
				bcm6856_sbpm_free(priv, bn0);
			head++;
			n++;
		}
		writeb_relaxed(head, c1_mem + 0x0110U + p);
	}

	for (i = 0; i < BCM6856_MAX_PORTS; i++)
		priv->tx_seq[i] = readb_relaxed(priv->bbh + BCM6856_BBH_HOST_TX_CNT + i);
	if (priv->pon_configured) {
		for (i = 0; i < 48U; i += 4U)
			writel_relaxed(readl_relaxed(c1_mem + BCM6856_C1_WAN_FP_CNT + i),
				       priv->bbh + BCM6856_BBH_WAN_FP_TX_CNT + i);
	}

	spin_unlock(&priv->tx_lock);
	spin_unlock_bh(&priv->hw_lock);
	mutex_unlock(&bcm6856_offload_lock);
}

static int bcm6856_do_set_rx_dma_core(bool enable, void __iomem *c3_mem,
				      struct device *dma_dev, void *ddr_va,
				      dma_addr_t ddr_pa)
{
	struct bcm6856_xrdp_priv *priv;
	unsigned long flags;
	bool was_running;

	mutex_lock(&bcm6856_offload_lock);
	priv = g_bcm6856_xrdp_priv;
	if (!priv) {
		mutex_unlock(&bcm6856_offload_lock);
		return -ENODEV;
	}
	if (enable) {
		if (!c3_mem || !ddr_va) {
			mutex_unlock(&bcm6856_offload_lock);
			return -EINVAL;
		}
		mutex_lock(&priv->state_lock);
		was_running = priv->rx_running;
		if (was_running) {
			spin_lock_irqsave(&priv->ier_lock, flags);
			priv->ier_mask &= ~BIT(0);
			writel_relaxed(priv->ier_mask,
				       priv->xrdp + BCM6856_XRDP_UBUS_SLV_IER);
			wmb();
			spin_unlock_irqrestore(&priv->ier_lock, flags);
			if (priv->rx_irq > 0)
				synchronize_irq(priv->rx_irq);
			if (priv->napi_dev)
				napi_disable(&priv->rx_napi);
		}

		spin_lock_bh(&priv->hw_lock);
		/*
		 * Flush Core 0 legacy RX ring synchronously BEFORE Core 3 begins
		 * touching unarbitrated global SBPM_NEXT (0x82d99024).
		 */
		bcm6856_bbh_rx_flush(priv);
		bcm6856_sbpm_free_wait(priv);
		priv->rx_c3_mem = c3_mem;
		priv->rx_c3_dma_dev = dma_dev;
		priv->rx_c3_ddr_va = ddr_va;
		priv->rx_c3_ddr_pa = ddr_pa;
		priv->rx_c3_cons = 0;
		if (priv->bbh)
			bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_TAP_C3_TAIL);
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
						       priv->xrdp + BCM6856_XRDP_UBUS_SLV_ISR);
					wmb();
					priv->ier_mask |= BIT(0);
					writel_relaxed(priv->ier_mask,
						       priv->xrdp + BCM6856_XRDP_UBUS_SLV_IER);
					wmb();
					napi_schedule_irqoff(&priv->rx_napi);
				} else {
					hrtimer_start(&priv->rx_timer,
						      ns_to_ktime(priv->poll_interval_ns),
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
				       priv->xrdp + BCM6856_XRDP_UBUS_SLV_IER);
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
						       priv->xrdp + BCM6856_XRDP_UBUS_SLV_ISR);
					wmb();
					priv->ier_mask |= BIT(0);
					writel_relaxed(priv->ier_mask,
						       priv->xrdp + BCM6856_XRDP_UBUS_SLV_IER);
					wmb();
					napi_schedule_irqoff(&priv->rx_napi);
				} else {
					hrtimer_start(&priv->rx_timer,
						      ns_to_ktime(priv->poll_interval_ns),
						      HRTIMER_MODE_REL);
				}
			}
			spin_unlock_irqrestore(&priv->ier_lock, flags);
		}
		mutex_unlock(&priv->state_lock);
	}
	mutex_unlock(&bcm6856_offload_lock);
	return 0;
}

static int bcm6856_do_set_rx_rss_core(bool enable, void __iomem *c7_mem,
				      struct device *dma_dev, void *ddr_va,
				      dma_addr_t ddr_pa)
{
	struct bcm6856_xrdp_priv *priv;
	unsigned long flags;
	bool was_running;

	mutex_lock(&bcm6856_offload_lock);
	priv = g_bcm6856_xrdp_priv;
	if (!priv) {
		mutex_unlock(&bcm6856_offload_lock);
		return -ENODEV;
	}
	if (enable) {
		if (!c7_mem || !ddr_va) {
			mutex_unlock(&bcm6856_offload_lock);
			return -EINVAL;
		}
		if (priv->rx_irq1 <= 0 || !priv->napi_dev1) {
			dev_warn(priv->dev,
				 "Core 7 RX RSS requires GIC_SPI 129 in DT\n");
			mutex_unlock(&bcm6856_offload_lock);
			return -EOPNOTSUPP;
		}
		mutex_lock(&priv->state_lock);
		was_running = priv->rx_running;
		spin_lock_irqsave(&priv->ier_lock, flags);
		WRITE_ONCE(priv->rx_c7_active, false);
		priv->ier_mask &= ~BIT(1);
		writel_relaxed(priv->ier_mask,
			       priv->xrdp + BCM6856_XRDP_UBUS_SLV_IER);
		wmb();
		spin_unlock_irqrestore(&priv->ier_lock, flags);

		synchronize_irq(priv->rx_irq1);
		if (was_running)
			napi_disable(&priv->rx_napi1);

		priv->rx_c7_mem = c7_mem;
		priv->rx_c7_dma_dev = dma_dev;
		priv->rx_c7_ddr_va = ddr_va;
		priv->rx_c7_ddr_pa = ddr_pa;
		priv->rx_c7_cons = 0;
		if (priv->bbh) {
			bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_TAP_C7_TAIL);
			bcm6856_be32_write(2U, priv->bbh + BCM6856_BBH_RX_IRQ1_ITR_VAL);
		}
		smp_wmb();

		if (was_running)
			napi_enable(&priv->rx_napi1);
		spin_lock_irqsave(&priv->ier_lock, flags);
		WRITE_ONCE(priv->rx_c7_active, true);
		if (was_running && !READ_ONCE(priv->stopping) &&
		    READ_ONCE(priv->use_rx_irq)) {
			writel_relaxed(BIT(1),
				       priv->xrdp + BCM6856_XRDP_UBUS_SLV_ISR);
			wmb();
			priv->ier_mask |= BIT(1);
			writel_relaxed(priv->ier_mask,
				       priv->xrdp + BCM6856_XRDP_UBUS_SLV_IER);
			wmb();
			napi_schedule_irqoff(&priv->rx_napi1);
		}
		spin_unlock_irqrestore(&priv->ier_lock, flags);
		mutex_unlock(&priv->state_lock);
	} else {
		mutex_lock(&priv->state_lock);
		was_running = priv->rx_running;
		spin_lock_irqsave(&priv->ier_lock, flags);
		WRITE_ONCE(priv->rx_c7_active, false);
		priv->ier_mask &= ~BIT(1);
		writel_relaxed(priv->ier_mask,
			       priv->xrdp + BCM6856_XRDP_UBUS_SLV_IER);
		wmb();
		spin_unlock_irqrestore(&priv->ier_lock, flags);

		if (priv->rx_irq1 > 0)
			synchronize_irq(priv->rx_irq1);
		if (was_running && priv->napi_dev1)
			napi_disable(&priv->rx_napi1);

		priv->rx_c7_mem = NULL;
		priv->rx_c7_dma_dev = NULL;
		priv->rx_c7_ddr_va = NULL;
		priv->rx_c7_ddr_pa = 0;

		if (was_running && priv->napi_dev1)
			napi_enable(&priv->rx_napi1);
		mutex_unlock(&priv->state_lock);
	}
	mutex_unlock(&bcm6856_offload_lock);
	return 0;
}

static void bcm6856_do_set_dpi_core(bool enable, void __iomem *c2_mem,
				    void __iomem *c2_wakeup,
				    void *ddr_va, dma_addr_t ddr_pa)
{
	struct bcm6856_xrdp_priv *priv;
	unsigned long flags;

	mutex_lock(&bcm6856_offload_lock);
	priv = g_bcm6856_xrdp_priv;
	if (!priv) {
		mutex_unlock(&bcm6856_offload_lock);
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
	mutex_unlock(&bcm6856_offload_lock);
}

static int bcm6856_do_alloc_pktgen_buf(u32 port_id, u32 len, u32 *fpm_idx_out,
				       void **va_out)
{
	struct bcm6856_xrdp_priv *priv;
	u32 raw_tok, fpm_idx;
	size_t fpm_off;

	if (!fpm_idx_out || !va_out || len < 60U || len > 1514U)
		return -EINVAL;

	mutex_lock(&bcm6856_offload_lock);
	priv = g_bcm6856_xrdp_priv;
	if (!priv || !READ_ONCE(priv->fpm_tx_ready) || !priv->fpm || !priv->fpm_pool) {
		mutex_unlock(&bcm6856_offload_lock);
		return -ENODEV;
	}
	raw_tok = readl_relaxed(priv->fpm + BCM6856_FPM_ALLOC_POOL2);
	if (!(raw_tok & BIT(31))) {
		mutex_unlock(&bcm6856_offload_lock);
		return -ENOMEM;
	}
	fpm_idx = (raw_tok >> 12) & 0xffffU;
	fpm_off = (size_t)fpm_idx * BCM6856_FPM_CHUNK_SIZE;
	if (fpm_off + 2048U > priv->fpm_size) {
		bcm6856_fpm_free_token(priv, fpm_idx, len);
		mutex_unlock(&bcm6856_offload_lock);
		return -ERANGE;
	}
	*fpm_idx_out = fpm_idx;
	*va_out = (u8 *)priv->fpm_pool + fpm_off;
	mutex_unlock(&bcm6856_offload_lock);
	return 0;
}

static void bcm6856_do_free_pktgen_buf(u32 fpm_idx, u32 len)
{
	struct bcm6856_xrdp_priv *priv;

	mutex_lock(&bcm6856_offload_lock);
	priv = g_bcm6856_xrdp_priv;
	if (priv && priv->fpm)
		bcm6856_fpm_free_token(priv, fpm_idx, len);
	mutex_unlock(&bcm6856_offload_lock);
}

static u32 bcm6856_do_read_umac_tx_pkts(u32 port_id)
{
	struct bcm6856_xrdp_priv *priv;
	u32 val = 0;

	if (port_id >= BCM6856_MAX_PORTS)
		return 0;
	mutex_lock(&bcm6856_offload_lock);
	priv = g_bcm6856_xrdp_priv;
	if (priv && priv->xrdp) {
		if (port_id == BCM6856_PORT_PON) {
			struct bcm6856_pon_bbh_cnts c;

			bcm6856_pon_sample_bbh_counters(priv, &c);
			val = (u32)(c.tx_ddrpkt + c.tx_srampkt);
		} else {
			val = readl_relaxed(bcm6856_umac_mib(priv, port_id) +
					    BCM6856_MIB_TX_PKTS);
		}
	}
	mutex_unlock(&bcm6856_offload_lock);
	return val;
}

static void bcm6856_do_set_tcam_enabled(bool enable)
{
	struct bcm6856_xrdp_priv *priv;

	mutex_lock(&bcm6856_offload_lock);
	priv = g_bcm6856_xrdp_priv;
	if (priv && priv->bbh) {
		spin_lock_bh(&priv->hw_lock);
		if (enable) {
			priv->fp_policy_flags |= BCM6856_FP_POLICY_TCAM_EN;
		} else {
			priv->fp_policy_flags &= ~BCM6856_FP_POLICY_TCAM_EN;
			bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_FP_TCAM_VERDICT_W2);
			bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_FP_TCAM_DIRECT_FLG);
			bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_FP_TCAM_DSCP_DIRTY);
		}
		bcm6856_be32_write(priv->fp_policy_flags,
				   priv->bbh + BCM6856_BBH_FP_POLICY_FLAGS);
		wmb();
		spin_unlock_bh(&priv->hw_lock);
	}
	mutex_unlock(&bcm6856_offload_lock);
}

static void bcm6856_do_get_tcam_stats(u32 *hits, u32 *drops, u32 *bypass,
				      u32 *direct, u32 *qos)
{
	struct bcm6856_xrdp_priv *priv;
	unsigned long flags;

	spin_lock_irqsave(&bcm6856_xrdp_reg_lock, flags);
	priv = g_bcm6856_xrdp_reg_priv;
	if (hits)
		*hits = (priv && priv->bbh) ?
			bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_TCAM_HITS) : 0U;
	if (drops)
		*drops = (priv && priv->bbh) ?
			 bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_TCAM_DROP) : 0U;
	if (bypass)
		*bypass = (priv && priv->bbh) ?
			  bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_TCAM_BYPASS) : 0U;
	if (direct)
		*direct = (priv && priv->bbh) ?
			  bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_TCAM_DIRECT) : 0U;
	if (qos)
		*qos = (priv && priv->bbh) ?
		       bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_STAT_TCAM_QOS) : 0U;
	spin_unlock_irqrestore(&bcm6856_xrdp_reg_lock, flags);
}

static u32 bcm6856_do_get_tcam_rule_hits(u16 slot)
{
	struct bcm6856_xrdp_priv *priv;
	unsigned long flags;
	u32 val = 0U;

	if (slot >= BCM6856_TCAM_RULE_HIT_SLOTS)
		return 0U;
	spin_lock_irqsave(&bcm6856_xrdp_reg_lock, flags);
	priv = g_bcm6856_xrdp_reg_priv;
	if (priv && priv->bbh)
		val = bcm6856_be32_read(priv->bbh + BCM6856_BBH_FP_TCAM_RULE_HITS +
					(u32)slot * 4U);
	spin_unlock_irqrestore(&bcm6856_xrdp_reg_lock, flags);
	return val;
}

static void bcm6856_do_clear_tcam_rule_hits(u16 slot, bool all)
{
	struct bcm6856_xrdp_priv *priv;
	u32 i;

	mutex_lock(&bcm6856_offload_lock);
	priv = g_bcm6856_xrdp_priv;
	if (priv && priv->bbh) {
		if (all) {
			for (i = 0; i < BCM6856_TCAM_RULE_HIT_SLOTS; i++)
				writel_relaxed(0U, priv->bbh + BCM6856_BBH_FP_TCAM_RULE_HITS + i * 4U);
			bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_FP_STAT_TCAM_HITS);
			bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_FP_STAT_TCAM_DROP);
			bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_FP_STAT_TCAM_BYPASS);
			bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_FP_STAT_TCAM_DIRECT);
			bcm6856_be32_write(0U, priv->bbh + BCM6856_BBH_FP_STAT_TCAM_QOS);
		} else if (slot < BCM6856_TCAM_RULE_HIT_SLOTS) {
			writel_relaxed(0U, priv->bbh + BCM6856_BBH_FP_TCAM_RULE_HITS + (u32)slot * 4U);
		}
		wmb();
	}
	mutex_unlock(&bcm6856_offload_lock);
}

/* ------------------------------------------------------------------
 * XRDP PON WAN (BBH_RX_WAN / BBH_TX_WAN / DMA1 / SDMA1 / DSPTCHR) API
 * Exported cleanly to loadable bcm6856_pon.ko (zero circular deps).
 * ------------------------------------------------------------------ */

static int bcm6856_do_register_pon_ops(const struct bcm6856_xrdp_pon_ops *ops)
{
	const struct bcm6856_xrdp_pon_ops *cur;
	int ret = 0;

	if (!ops)
		return -EINVAL;

	mutex_lock(&bcm6856_pon_ops_lock);
	cur = rcu_dereference_protected(bcm6856_pon_ops,
					lockdep_is_held(&bcm6856_pon_ops_lock));
	if (cur && cur != ops)
		ret = -EBUSY;
	else
		rcu_assign_pointer(bcm6856_pon_ops, ops);
	mutex_unlock(&bcm6856_pon_ops_lock);
	return ret;
}

static void bcm6856_do_unregister_pon_ops(void)
{
	bool removed = false;

	mutex_lock(&bcm6856_pon_ops_lock);
	if (rcu_dereference_protected(bcm6856_pon_ops,
				      lockdep_is_held(&bcm6856_pon_ops_lock))) {
		RCU_INIT_POINTER(bcm6856_pon_ops, NULL);
		removed = true;
	}
	mutex_unlock(&bcm6856_pon_ops_lock);

	/* R-MAC-03: synchronize_rcu() strictly outside all spinlocks */
	if (removed)
		synchronize_rcu();
}

static int bcm6856_do_pon_configure(enum bcm6856_xrdp_pon_mode mode, bool enable)
{
	static const u32 wan_viqs[2] = {
		BCM6856_DSPTCHR_WAN_VIQ_NORM,
		BCM6856_DSPTCHR_WAN_VIQ_EXCL,
	};
	struct bcm6856_xrdp_priv *priv;
	struct bcm6856_port *pon_port;
	void __iomem *rxw, *txw, *txl, *dma1, *sdma1, *disp;
	bool is_epon;
	u32 i, v, cohr0, qdes6, qdes13, macmode_val;

	if (enable &&
	    mode != BCM6856_XRDP_PON_GPON &&
	    mode != BCM6856_XRDP_PON_XGPON &&
	    mode != BCM6856_XRDP_PON_EPON1G &&
	    mode != BCM6856_XRDP_PON_EPON10G)
		return -EINVAL;

	mutex_lock(&bcm6856_offload_lock);
	priv = g_bcm6856_xrdp_priv;
	if (!priv || !priv->xrdp || !priv->bbh || READ_ONCE(priv->stopping)) {
		mutex_unlock(&bcm6856_offload_lock);
		return -ENODEV;
	}

	rxw = bcm6856_bbh_rx_wan_regs(priv);
	txw = bcm6856_bbh_tx_wan_regs(priv);
	txl = priv->xrdp + BCM6856_XRDP_BBH_TX_LAN;
	dma1 = bcm6856_dma1_regs(priv);
	sdma1 = bcm6856_sdma1_regs(priv);
	disp = bcm6856_dsptchr_regs(priv);
	pon_port = priv->ports[BCM6856_PORT_PON];

	mutex_lock(&priv->state_lock);
	spin_lock_bh(&priv->hw_lock);
	spin_lock(&priv->tx_lock);

	if (!enable || mode == BCM6856_XRDP_PON_NONE) {
		writel_relaxed(0U, rxw + BCM6856_BBH_RX_ENABLE);
		wmb();

		/* RMW DSPTCHR VQ_EN WAN bits 6 & 13 ONLY (never touch LAN VIQ 0..5, 7..12) */
		v = readl_relaxed(disp + BCM6856_DSPTCHR_VQ_EN);
		writel_relaxed(v & ~BCM6856_DSPTCHR_WAN_VIQ_MASK,
			       disp + BCM6856_DSPTCHR_VQ_EN);

		bcm6856_pon_tx_cfg_writeb_locked(priv, 3U, 0U);
		bcm6856_pon_tx_cfg_writeb_locked(priv, 7U, 0U);
		wmb();

		WRITE_ONCE(priv->pon_tx_en, false);
		WRITE_ONCE(priv->pon_mode, BCM6856_XRDP_PON_NONE);
		WRITE_ONCE(priv->pon_configured, false);
		if (pon_port) {
			WRITE_ONCE(pon_port->link, 0);
			pon_port->speed = SPEED_UNKNOWN;
			pon_port->duplex = DUPLEX_UNKNOWN;
		}
		spin_unlock(&priv->tx_lock);
		spin_unlock_bh(&priv->hw_lock);

		if (pon_port && pon_port->ndev && netif_carrier_ok(pon_port->ndev))
			netif_carrier_off(pon_port->ndev);
		bcm6856_rx_engine_update_locked(priv);
		mutex_unlock(&priv->state_lock);
		mutex_unlock(&bcm6856_offload_lock);
		return 0;
	}

	is_epon = (mode == BCM6856_XRDP_PON_EPON1G ||
		   mode == BCM6856_XRDP_PON_EPON10G);

	/* 1. Quiesce BBH_RX_WAN + WAN DSPTCHR VIQ 6/13 and pulse WAN resets ONLY */
	writel_relaxed(0U, rxw + BCM6856_BBH_RX_ENABLE);
	v = readl_relaxed(disp + BCM6856_DSPTCHR_VQ_EN);
	writel_relaxed(v & ~BCM6856_DSPTCHR_WAN_VIQ_MASK,
		       disp + BCM6856_DSPTCHR_VQ_EN);
	wmb();
	writel_relaxed(0x000000ffU, rxw + BCM6856_BBH_RX_RXRSTRST);
	writel_relaxed(0x00007fffU, txw + BCM6856_BBH_TX_TXRSTCMD);
	writel_relaxed(0x0000ffffU, dma1 + BCM6856_DMA_PTRRST);
	writel_relaxed(0x0000ffffU, sdma1 + BCM6856_DMA_PTRRST);
	wmb();
	udelay(10);
	writel_relaxed(0U, rxw + BCM6856_BBH_RX_RXRSTRST);
	writel_relaxed(0U, txw + BCM6856_BBH_TX_TXRSTCMD);
	writel_relaxed(0U, dma1 + BCM6856_DMA_PTRRST);
	writel_relaxed(0U, sdma1 + BCM6856_DMA_PTRRST);
	wmb();

	/*
	 * 2. Configure dedicated DDR DMA1 (0x82d99c00) & PSRAM SDMA1 (0x82d9a400):
	 *   - Peripheral 0 = BBH_TX_WAN (tx_src=0x2e, rx_src=0x1f): 5 writes / 30 reads
	 *   - Peripheral 6 = BBH_RX_WAN (rx_src=0x2d): 32 writes / 0 reads
	 * Matches BCM6856 silicon peripheral index table (never alias 0x2d onto periph 0!).
	 */
	writel_relaxed(5U, dma1 + BCM6856_DMA_NUM_OF_WRITES(0));
	writel_relaxed(30U, dma1 + BCM6856_DMA_NUM_OF_READS(0));
	writel_relaxed((2U << 8) | 3U, dma1 + BCM6856_DMA_U_THRESH(0));
	writel_relaxed((8U << 4) | 4U, dma1 + BCM6856_DMA_PRI(0));
	writel_relaxed(0x2e1fU, dma1 + BCM6856_DMA_PERIPH_SOURCE(0));
	writel_relaxed((1U << 8) | 1U, dma1 + BCM6856_DMA_WEIGHT(0));
	writel_relaxed(32U, dma1 + BCM6856_DMA_NUM_OF_WRITES(6));
	writel_relaxed(0U, dma1 + BCM6856_DMA_NUM_OF_READS(6));
	writel_relaxed((6U << 8) | 8U, dma1 + BCM6856_DMA_U_THRESH(6));
	writel_relaxed((8U << 4) | 4U, dma1 + BCM6856_DMA_PRI(6));
	writel_relaxed(0x002dU, dma1 + BCM6856_DMA_PERIPH_SOURCE(6));
	writel_relaxed((1U << 8) | 1U, dma1 + BCM6856_DMA_WEIGHT(6));
	writel_relaxed(0x08U, dma1 + BCM6856_DMA_MAX_OTF);

	writel_relaxed(5U, sdma1 + BCM6856_DMA_NUM_OF_WRITES(0));
	writel_relaxed(30U, sdma1 + BCM6856_DMA_NUM_OF_READS(0));
	writel_relaxed((2U << 8) | 3U, sdma1 + BCM6856_DMA_U_THRESH(0));
	writel_relaxed((8U << 4) | 4U, sdma1 + BCM6856_DMA_PRI(0));
	writel_relaxed(0x2e1fU, sdma1 + BCM6856_DMA_PERIPH_SOURCE(0));
	writel_relaxed((1U << 8) | 1U, sdma1 + BCM6856_DMA_WEIGHT(0));
	writel_relaxed(32U, sdma1 + BCM6856_DMA_NUM_OF_WRITES(6));
	writel_relaxed(0U, sdma1 + BCM6856_DMA_NUM_OF_READS(6));
	writel_relaxed((6U << 8) | 8U, sdma1 + BCM6856_DMA_U_THRESH(6));
	writel_relaxed((8U << 4) | 4U, sdma1 + BCM6856_DMA_PRI(6));
	writel_relaxed(0x002dU, sdma1 + BCM6856_DMA_PERIPH_SOURCE(6));
	writel_relaxed((1U << 8) | 1U, sdma1 + BCM6856_DMA_WEIGHT(6));
	writel_relaxed(0x08U, sdma1 + BCM6856_DMA_MAX_OTF);

	/* 3. Configure BBH_TX_WAN (0x82d92000) */
	writel_relaxed((u32)mode, txw + BCM6856_BBH_TX_MACTYPE);
	writel_relaxed(0x17301614U, txw + BCM6856_BBH_TX_BBCFG_1);
	writel_relaxed(0x00000000U, txw + BCM6856_BBH_TX_BBCFG_2);
	writel_relaxed(readl_relaxed(txl + BCM6856_BBH_TX_DDR_CFG),
		       txw + BCM6856_BBH_TX_DDR_CFG);
	writel_relaxed(0x03470346U, txw + BCM6856_BBH_TX_RNRCFG_1(0));
	writel_relaxed(0x03470346U, txw + BCM6856_BBH_TX_RNRCFG_1(1));
	writel_relaxed(0x000f0340U, txw + BCM6856_BBH_TX_RNRCFG_2(0));
	writel_relaxed(0x000f0340U, txw + BCM6856_BBH_TX_RNRCFG_2(1));
	writel_relaxed(is_epon ? 0x01100780U : 0x00100780U,
		       txw + BCM6856_BBH_TX_DMACFG);
	writel_relaxed(is_epon ? 0x01080780U : 0x00080780U,
		       txw + BCM6856_BBH_TX_SDMACFG);
	writel_relaxed(readl_relaxed(txl + BCM6856_BBH_TX_SBPMCFG) & ~0x3U,
		       txw + BCM6856_BBH_TX_SBPMCFG);
	if (priv->fpm_phys) {
		writel_relaxed(lower_32_bits(priv->fpm_phys),
			       txw + BCM6856_BBH_TX_DDRTMBASEL0);
		writel_relaxed(lower_32_bits(priv->fpm_phys),
			       txw + BCM6856_BBH_TX_DDRTMBASEL1);
		writel_relaxed(upper_32_bits(priv->fpm_phys),
			       txw + BCM6856_BBH_TX_DDRTMBASEH0);
		writel_relaxed(upper_32_bits(priv->fpm_phys),
			       txw + BCM6856_BBH_TX_DDRTMBASEH1);
	} else {
		writel_relaxed(readl_relaxed(txl + BCM6856_BBH_TX_DDRTMBASEL0),
			       txw + BCM6856_BBH_TX_DDRTMBASEL0);
		writel_relaxed(readl_relaxed(txl + BCM6856_BBH_TX_DDRTMBASEL1),
			       txw + BCM6856_BBH_TX_DDRTMBASEL1);
		writel_relaxed(readl_relaxed(txl + BCM6856_BBH_TX_DDRTMBASEH0),
			       txw + BCM6856_BBH_TX_DDRTMBASEH0);
		writel_relaxed(readl_relaxed(txl + BCM6856_BBH_TX_DDRTMBASEH1),
			       txw + BCM6856_BBH_TX_DDRTMBASEH1);
	}
	writel_relaxed(0x12047c5eU, txw + BCM6856_BBH_TX_DFIFOCTRL);
	writel_relaxed(0x00000001U, txw + BCM6856_BBH_TX_ARB_CFG);
	writel_relaxed(0x00000000U, txw + BCM6856_BBH_TX_BBROUTE);
	writel_relaxed(0xffffffffU, txw + BCM6856_BBH_TX_PERQTASK);
	writel_relaxed(0x00000000U, txw + BCM6856_BBH_TX_CLK_GATE);

	/* Program 40 WAN PD FIFOs (20 paired registers, total <= 256 internal PDs) */
	for (i = 0; i < 20U; i++) {
		u32 q0 = i * 2U;
		u32 q1 = q0 + 1U;
		u32 b0 = 0, b1 = 0, s0 = 0, s1 = 0;

		if (mode == BCM6856_XRDP_PON_EPON10G) {
			if (q0 < 16U) {
				b0 = q0 * 16U;
				s0 = 15U;
			}
			if (q1 < 16U) {
				b1 = q1 * 16U;
				s1 = 15U;
			}
		} else if (mode == BCM6856_XRDP_PON_EPON1G) {
			if (q0 < 16U) {
				b0 = q0 * 6U;
				s0 = 5U;
			}
			if (q1 < 16U) {
				b1 = q1 * 6U;
				s1 = 5U;
			}
		} else {
			/* GPON / XG-PON1: 40 T-CONTs x 6 PDs = 240 <= 256 */
			b0 = q0 * 6U;
			s0 = 5U;
			b1 = q1 * 6U;
			s1 = 5U;
		}
		writel_relaxed(0U, txw + BCM6856_BBH_TX_Q2RNR(i));
		writel_relaxed((b1 << 16) | b0,
			       txw + BCM6856_BBH_TX_WAN_PDBASE(i));
		writel_relaxed((s1 << 16) | s0,
			       txw + BCM6856_BBH_TX_WAN_PDSIZE(i));
		writel_relaxed(0U, txw + BCM6856_BBH_TX_WAN_PDWKUPH(i));
		writel_relaxed(0x0fff0fffU,
			       txw + BCM6856_BBH_TX_WAN_PD_BYTE_TH(i));
	}
	writel_relaxed(0U, txw + BCM6856_BBH_TX_WAN_PD_BYTE_TH_EN);
	writel_relaxed(1U, txw + BCM6856_BBH_TX_WAN_PDEMPTY);
	/* Point EPON STS & MSG Runner egress writebacks to unused Core 0 SRAM (0x1e00..0x1eff) + task 0x0f */
	for (i = 0; i < 2U; i++) {
		writel_relaxed(0x03d0U, txw + BCM6856_BBH_TX_WAN_STSRNRCFG_1(i)); /* 0x1e80 */
		writel_relaxed((0x0fU << 16) | 0x03c0U,
			       txw + BCM6856_BBH_TX_WAN_STSRNRCFG_2(i)); /* 0x1e00, task 15 */
		writel_relaxed(0x03d2U, txw + BCM6856_BBH_TX_WAN_MSGRNRCFG_1(i)); /* 0x1e90 */
		writel_relaxed((0x0fU << 16) | 0x03d4U,
			       txw + BCM6856_BBH_TX_WAN_MSGRNRCFG_2(i)); /* 0x1ea0, task 15 */
	}
	writel_relaxed(is_epon ? BIT(3) : 0U, txw + BCM6856_BBH_TX_WAN_EPNCFG);
	writel_relaxed(0U, txw + BCM6856_BBH_TX_WAN_TS);
	writel_relaxed(BCM6856_PON_MAX_MTU, txw + BCM6856_BBH_TX_WAN_MAXWLEN);

	/* Seed clean default Ethernet FLOW2PORT table (flows 0..255) */
	for (i = 0; i < BCM6856_PON_MAX_FLOWS; i++)
		writel_relaxed(BIT(26) | (i << 18) | BIT(16),
			       txw + BCM6856_BBH_TX_WAN_FLOW2PORT);

	/* 4. Configure BBH_RX_WAN (0x82d95800) */
	switch (mode) {
	case BCM6856_XRDP_PON_GPON:
		macmode_val = 0U;
		break;
	case BCM6856_XRDP_PON_XGPON:
		macmode_val = 2U;
		break;
	case BCM6856_XRDP_PON_EPON1G:
		macmode_val = 1U;
		break;
	case BCM6856_XRDP_PON_EPON10G:
		macmode_val = 3U;
		break;
	default:
		macmode_val = 0U;
		break;
	}
	writel_relaxed(0x00301216U, rxw + BCM6856_BBH_RX_BBCFG);
	/* Normal VIQ = 6, Exclusive (MPCP/OAM/PLOAM) VIQ = 13 (matches U-Boot/OEM DSPTCHR) */
	writel_relaxed((BCM6856_DSPTCHR_WAN_VIQ_EXCL << 8) |
		       BCM6856_DSPTCHR_WAN_VIQ_NORM,
		       rxw + BCM6856_BBH_RX_DISPVIQ);
	writel_relaxed(is_epon ? 0x88080000U : 0U,
		       rxw + BCM6856_BBH_RX_PATTERNDATALSB);
	writel_relaxed(0U, rxw + BCM6856_BBH_RX_PATTERNDATAMSB);
	writel_relaxed(is_epon ? 0xfffe0000U : 0U,
		       rxw + BCM6856_BBH_RX_PATTERNMASKLSB);
	writel_relaxed(0U, rxw + BCM6856_BBH_RX_PATTERNMASKMSB);
	/* BIT(20) = exc_en: route EPON MPCP/OAM (0x8808/0x8809) or GPON/XGPON PLOAM to VIQ 13 */
	writel_relaxed(is_epon ? 0x00110100U : 0x00300003U,
		       rxw + BCM6856_BBH_RX_EXCLQCFG);
	writel_relaxed(0U, rxw + BCM6856_BBH_RX_SDMAADDR);
	writel_relaxed(0x00002020U, rxw + BCM6856_BBH_RX_SDMACFG);
	writel_relaxed(0x40400e40U, rxw + BCM6856_BBH_RX_MINPKT0);
	writel_relaxed(0x07bc07d0U, rxw + BCM6856_BBH_RX_MAXPKT0);
	writel_relaxed(0x07d007d0U, rxw + BCM6856_BBH_RX_MAXPKT1);
	writel_relaxed(BCM6856_BBH_RX_HDR_OFF, rxw + BCM6856_BBH_RX_SOPOFFSET);
	writel_relaxed(0U, rxw + BCM6856_BBH_RX_FLOWCTRL);
	writel_relaxed(0U, rxw + BCM6856_BBH_RX_CRCOMITDIS);
	writel_relaxed(0U, rxw + BCM6856_BBH_RX_G9991EN);
	writel_relaxed(0xffU, rxw + BCM6856_BBH_RX_PERFLOWTH);
	writel_relaxed(0U, rxw + BCM6856_BBH_RX_PERFLOWSETS);
	writel_relaxed(0U, rxw + BCM6856_BBH_RX_MINPKTSEL0);
	writel_relaxed(0U, rxw + BCM6856_BBH_RX_MINPKTSEL1);
	writel_relaxed(0U, rxw + BCM6856_BBH_RX_MAXPKTSEL0);
	writel_relaxed(0U, rxw + BCM6856_BBH_RX_MAXPKTSEL1);
	writel_relaxed(macmode_val, rxw + BCM6856_BBH_RX_MACMODE);
	writel_relaxed(0x0fU, rxw + BCM6856_BBH_RX_SBPMCFG);
	writel_relaxed(0U, rxw + BCM6856_BBH_RX_NONETH);
	writel_relaxed(0U, rxw + BCM6856_BBH_RX_CLK_GATE);

	/*
	 * 5. DSPTCHR (0x82d80000) WAN VIQ 6 (normal) & VIQ 13 (exclusive) delta ONLY!
	 * Zero touch to LAN VIQs 0..5 & 7..12. Silicon Q_LIMITS layout is:
	 *   bits[9:0]   = q_max_limit (0x3a1 = 929)
	 *   bits[19:10] = q_min_limit (VIQ 6 = 16, VIQ 13 = 4, matching GLB_POOL_GUARANTEED=0x93)
	 */
	cohr0 = readl_relaxed(disp + BCM6856_DSPTCHR_Q_COHRENCY(0));
	if ((!readl_relaxed(disp + BCM6856_DSPTCHR_QDES_HEAD(BCM6856_DSPTCHR_WAN_VIQ_NORM)) &&
	     !readl_relaxed(disp + BCM6856_DSPTCHR_QDES_TAIL(BCM6856_DSPTCHR_WAN_VIQ_NORM))) ||
	    (!readl_relaxed(disp + BCM6856_DSPTCHR_QDES_HEAD(BCM6856_DSPTCHR_WAN_VIQ_EXCL)) &&
	     !readl_relaxed(disp + BCM6856_DSPTCHR_QDES_TAIL(BCM6856_DSPTCHR_WAN_VIQ_EXCL)))) {
		/*
		 * Fallback only if bootloader did not pre-allocate VIQ 6 / 13:
		 * momentarily mask LAN DSPTCHR_VQ_EN bits 0..5 and quiesce
		 * before popping shared FLLDES_HEAD/FLLDES_BFOUT.
		 */
		u32 saved_vq_en = readl_relaxed(disp + BCM6856_DSPTCHR_VQ_EN);

		writel_relaxed(saved_vq_en & ~0x3fU,
			       disp + BCM6856_DSPTCHR_VQ_EN);
		wmb();
		udelay(20);

		for (i = 0U; i < ARRAY_SIZE(wan_viqs); i++) {
			u32 q = wan_viqs[i];
			u32 qh = readl_relaxed(disp + BCM6856_DSPTCHR_QDES_HEAD(q));
			u32 qt = readl_relaxed(disp + BCM6856_DSPTCHR_QDES_TAIL(q));

			if (!qh && !qt) {
				u32 avail = readl_relaxed(disp + BCM6856_DSPTCHR_FLLDES_BUFAVAIL);
				u32 fhead = readl_relaxed(disp + BCM6856_DSPTCHR_FLLDES_HEAD) & 0x3ffU;
				u32 ftail = readl_relaxed(disp + BCM6856_DSPTCHR_FLLDES_TAIL) & 0x3ffU;

				if (avail >= 4U && fhead != ftail) {
					u32 next = (readl_relaxed(disp + BCM6856_DSPTCHR_BDRAM_NEXT(fhead)) >> 2) & 0x3ffU;
					u32 bfout = readl_relaxed(disp + BCM6856_DSPTCHR_FLLDES_BFOUT);

					writel_relaxed(fhead, disp + BCM6856_DSPTCHR_QDES_HEAD(q));
					writel_relaxed(fhead, disp + BCM6856_DSPTCHR_QDES_TAIL(q));
					writel_relaxed(next, disp + BCM6856_DSPTCHR_FLLDES_HEAD);
					writel_relaxed(bfout + 1U, disp + BCM6856_DSPTCHR_FLLDES_BFOUT);
					wmb();
				}
			}
		}

		writel_relaxed(saved_vq_en, disp + BCM6856_DSPTCHR_VQ_EN);
		wmb();
	}
	qdes6 = readl_relaxed(disp + BCM6856_DSPTCHR_QDES_HEAD(BCM6856_DSPTCHR_WAN_VIQ_NORM));
	qdes13 = readl_relaxed(disp + BCM6856_DSPTCHR_QDES_HEAD(BCM6856_DSPTCHR_WAN_VIQ_EXCL));
	if (!qdes6 || !qdes13)
		dev_warn(priv->dev,
			 "DSPTCHR VIQ 6/13 FLL head empty (qdes6=0x%x qdes13=0x%x fll_avail=%u)\n",
			 qdes6, qdes13,
			 readl_relaxed(disp + BCM6856_DSPTCHR_FLLDES_BUFAVAIL));
	writel_relaxed(0xff3ff3ffU,
		       disp + BCM6856_DSPTCHR_CNGS_PARAMS(BCM6856_DSPTCHR_WAN_VIQ_NORM));
	writel_relaxed(0xff3ff3ffU,
		       disp + BCM6856_DSPTCHR_CNGS_PARAMS(BCM6856_DSPTCHR_WAN_VIQ_EXCL));
	writel_relaxed(0xff3ff3ffU,
		       disp + BCM6856_DSPTCHR_EGRS_CONGSTN(BCM6856_DSPTCHR_WAN_VIQ_NORM));
	writel_relaxed(0xff3ff3ffU,
		       disp + BCM6856_DSPTCHR_EGRS_CONGSTN(BCM6856_DSPTCHR_WAN_VIQ_EXCL));
	writel_relaxed((16U << 10) | 0x3a1U,
		       disp + BCM6856_DSPTCHR_Q_LIMITS(BCM6856_DSPTCHR_WAN_VIQ_NORM));
	writel_relaxed((4U << 10) | 0x3a1U,
		       disp + BCM6856_DSPTCHR_Q_LIMITS(BCM6856_DSPTCHR_WAN_VIQ_EXCL));
	writel_relaxed(cohr0,
		       disp + BCM6856_DSPTCHR_Q_COHRENCY(BCM6856_DSPTCHR_WAN_VIQ_NORM));
	writel_relaxed(cohr0,
		       disp + BCM6856_DSPTCHR_Q_COHRENCY(BCM6856_DSPTCHR_WAN_VIQ_EXCL));
	/* Credit return to BBH_RX_WAN (BB_ID=0x2d): addr=2 (normal), addr=3 (excl) */
	writel_relaxed(0x0002002dU,
		       disp + BCM6856_DSPTCHR_CRDT_CFG(BCM6856_DSPTCHR_WAN_VIQ_NORM));
	writel_relaxed(0x0003002dU,
		       disp + BCM6856_DSPTCHR_CRDT_CFG(BCM6856_DSPTCHR_WAN_VIQ_EXCL));
	v = readl_relaxed(disp + BCM6856_DSPTCHR_Q_DEST);
	writel_relaxed(v & ~BCM6856_DSPTCHR_WAN_VIQ_MASK,
		       disp + BCM6856_DSPTCHR_Q_DEST);
	for (i = 0; i < 8U; i++) {
		v = readl_relaxed(disp + BCM6856_DSPTCHR_MASK_MSK_Q(i));
		if (v & 0x3fU)
			writel_relaxed(v | BCM6856_DSPTCHR_WAN_VIQ_MASK,
				       disp + BCM6856_DSPTCHR_MASK_MSK_Q(i));
	}
	v = readl_relaxed(disp + BCM6856_DSPTCHR_MASK_DLY_Q);
	if (v & 0x3fU)
		writel_relaxed(v | BCM6856_DSPTCHR_WAN_VIQ_MASK,
			       disp + BCM6856_DSPTCHR_MASK_DLY_Q);
	v = readl_relaxed(disp + BCM6856_DSPTCHR_MASK_NON_DLY_Q);
	if (v & 0x3fU)
		writel_relaxed(v | BCM6856_DSPTCHR_WAN_VIQ_MASK,
			       disp + BCM6856_DSPTCHR_MASK_NON_DLY_Q);
	wmb();
	v = readl_relaxed(disp + BCM6856_DSPTCHR_VQ_EN);
	writel_relaxed(v | BCM6856_DSPTCHR_WAN_VIQ_MASK,
		       disp + BCM6856_DSPTCHR_VQ_EN);

	/* 6. Populate Core 0 RX_FLOW_TABLE[0..255] -> virtual_port=6 (pon0) */
	for (i = 0; i < BCM6856_PON_MAX_FLOWS; i++) {
		writeb_relaxed((u8)(BCM6856_PORT_PON << 3),
			       priv->bbh + BCM6856_BBH_RX_FLOW_TABLE + i * 2U);
		writeb_relaxed((u8)i,
			       priv->bbh + BCM6856_BBH_RX_FLOW_TABLE + i * 2U + 1U);
	}

	/* 7. Zero WAN TX sequence/counters & write PON_TX_CFG in Core 0 (and Core 1) */
	for (i = 0; i < 48U; i += 4U) {
		writel_relaxed(0U, priv->bbh + BCM6856_BBH_WAN_TX_SEQ + i);
		writel_relaxed(0U, priv->bbh + BCM6856_BBH_WAN_HOST_TX_CNT + i);
		writel_relaxed(0U, priv->bbh + BCM6856_BBH_WAN_FP_TX_CNT + i);
	}
	for (i = 0; i < 16U; i += 4U) {
		writel_relaxed(0U, priv->bbh + BCM6856_BBH_WAN_WKUP_SCRATCH + i);
		writel_relaxed(0U, priv->bbh + BCM6856_BBH_PON_TX_CFG + i);
	}
	for (i = 0; i < 32U; i += 4U)
		writel_relaxed(0xffffffffU,
			       priv->bbh + BCM6856_BBH_PON_ENCAP_MAP + i);

	priv->pon_mode = mode;
	priv->pon_def_flow = 0U;
	priv->pon_def_tcont = 0U;
	priv->pon_omci_flow = 0xffU;
	priv->pon_omci_tcont = 0U;
	priv->tx_seq[BCM6856_PORT_PON] = 0U;
	writeb_relaxed(0U, priv->bbh + BCM6856_BBH_HOST_TX_CNT + BCM6856_PORT_PON);
	writeb_relaxed(0U, priv->bbh + BCM6856_BBH_FP_TX_CNT + BCM6856_PORT_PON);
	WRITE_ONCE(priv->pon_tx_en, false);
	WRITE_ONCE(priv->pon_configured, true);

	writeb_relaxed(priv->pon_def_flow,
		       priv->bbh + BCM6856_BBH_PON_TX_CFG + 0U);
	writeb_relaxed(priv->pon_def_tcont,
		       priv->bbh + BCM6856_BBH_PON_TX_CFG + 1U);
	writeb_relaxed(priv->pon_omci_flow,
		       priv->bbh + BCM6856_BBH_PON_TX_CFG + 2U);
	writeb_relaxed((u8)mode,
		       priv->bbh + BCM6856_BBH_PON_TX_CFG + 3U);
	writeb_relaxed(0U, priv->bbh + BCM6856_BBH_PON_TX_CFG + 7U);

	if (priv->tx_core1_active && priv->tx_c1_mem) {
		for (i = 0; i < 48U; i += 4U) {
			writel_relaxed(0U, priv->tx_c1_mem + BCM6856_C1_WAN_SEQ + i);
			writel_relaxed(0U, priv->tx_c1_mem + BCM6856_C1_WAN_HOST_CNT + i);
			writel_relaxed(0U, priv->tx_c1_mem + BCM6856_C1_WAN_FP_CNT + i);
		}
		for (i = 0; i < 16U; i += 4U)
			writel_relaxed(readl_relaxed(priv->bbh + BCM6856_BBH_PON_TX_CFG + i),
				       priv->tx_c1_mem + BCM6856_C1_PON_CFG + i);
	}

	/* 8. Enable BBH_RX_WAN last */
	wmb();
	writel_relaxed(0x3U, rxw + BCM6856_BBH_RX_ENABLE);
	wmb();

	spin_unlock(&priv->tx_lock);
	spin_unlock_bh(&priv->hw_lock);

	bcm6856_rx_engine_update_locked(priv);
	mutex_unlock(&priv->state_lock);
	mutex_unlock(&bcm6856_offload_lock);

	dev_info(priv->dev,
		 "XRDP PON WAN configured (mode=%u, BBH_RX/TX_WAN + DMA1/SDMA1 + DSPTCHR VIQ6/13 active)\n",
		 mode);
	return 0;
}

static int bcm6856_do_pon_set_link(bool up, u32 speed_mbps)
{
	struct bcm6856_xrdp_priv *priv;
	struct bcm6856_port *port;
	bool prev_up;
	int prev_speed;

	mutex_lock(&bcm6856_offload_lock);
	priv = g_bcm6856_xrdp_priv;
	if (!priv || !priv->bbh) {
		mutex_unlock(&bcm6856_offload_lock);
		return -ENODEV;
	}

	port = priv->ports[BCM6856_PORT_PON];
	if (!port || !port->ndev) {
		mutex_unlock(&bcm6856_offload_lock);
		return -ENODEV;
	}

	if (up && !speed_mbps) {
		switch (READ_ONCE(priv->pon_mode)) {
		case BCM6856_XRDP_PON_XGPON:
		case BCM6856_XRDP_PON_EPON10G:
			speed_mbps = 10000U;
			break;
		case BCM6856_XRDP_PON_GPON:
			speed_mbps = 2500U;
			break;
		case BCM6856_XRDP_PON_EPON1G:
			speed_mbps = 1250U;
			break;
		default:
			speed_mbps = 2500U;
			break;
		}
	}

	mutex_lock(&priv->state_lock);
	prev_up = !!READ_ONCE(port->link);
	prev_speed = port->speed;

	/* R-NETDEV-01: never flap carrier when state & speed are unchanged */
	if (prev_up == up && (!up || prev_speed == (int)speed_mbps)) {
		mutex_unlock(&priv->state_lock);
		mutex_unlock(&bcm6856_offload_lock);
		return 0;
	}

	spin_lock_bh(&priv->tx_lock);
	WRITE_ONCE(priv->pon_tx_en, up);
	bcm6856_pon_tx_cfg_writeb_locked(priv, 7U, up ? 1U : 0U);
	wmb();
	WRITE_ONCE(port->link, up ? 1 : 0);
	port->speed = up ? (int)speed_mbps : SPEED_UNKNOWN;
	port->duplex = up ? DUPLEX_FULL : DUPLEX_UNKNOWN;
	spin_unlock_bh(&priv->tx_lock);

	if (up != prev_up) {
		if (up)
			netif_carrier_on(port->ndev);
		else
			netif_carrier_off(port->ndev);
	}
	mutex_unlock(&priv->state_lock);
	mutex_unlock(&bcm6856_offload_lock);

	if (up)
		netdev_info(port->ndev, "PON link UP (%u Mbps full-duplex)\n",
			    speed_mbps);
	else
		netdev_info(port->ndev, "PON link DOWN\n");
	return 0;
}

static int bcm6856_do_pon_cfg_flow(u8 wan_flow, u16 gem_port_id, u8 tcont_q,
				   bool is_omci, bool enc_en, bool enable)
{
	struct bcm6856_xrdp_priv *priv;
	void __iomem *rxw, *txw;
	u32 f2p;
	u8 rx_byte0;

	if (enable && tcont_q >= BCM6856_PON_MAX_TCONTS)
		return -EINVAL;

	mutex_lock(&bcm6856_offload_lock);
	priv = g_bcm6856_xrdp_priv;
	if (!priv || !priv->xrdp || !priv->bbh || READ_ONCE(priv->stopping)) {
		mutex_unlock(&bcm6856_offload_lock);
		return -ENODEV;
	}

	rxw = bcm6856_bbh_rx_wan_regs(priv);
	txw = bcm6856_bbh_tx_wan_regs(priv);

	spin_lock_bh(&priv->hw_lock);
	spin_lock(&priv->tx_lock);

	/* 1. BBH_TX_WAN FLOW2PORT (+0x354): bit16=is_eth(1)/OMCI(0), bit17=enc_en */
	f2p = BIT(26) | ((u32)wan_flow << 18);
	if (enable)
		f2p |= (u32)gem_port_id | (is_omci ? 0U : BIT(16)) |
		       (enc_en ? BIT(17) : 0U);
	else
		f2p |= BIT(16);
	writel_relaxed(f2p, txw + BCM6856_BBH_TX_WAN_FLOW2PORT);

	/* 2. BBH_RX_WAN MIN/MAXPKTSEL for flows 0..31 (profile 1 = OMCI 14..1980B) */
	if (wan_flow < 32U) {
		u32 shift = (u32)(wan_flow & 0x0fU) * 2U;
		u32 prof = (enable && is_omci) ? 1U : 0U;
		u32 min_off = (wan_flow < 16U) ? BCM6856_BBH_RX_MINPKTSEL0 :
						 BCM6856_BBH_RX_MINPKTSEL1;
		u32 max_off = (wan_flow < 16U) ? BCM6856_BBH_RX_MAXPKTSEL0 :
						 BCM6856_BBH_RX_MAXPKTSEL1;
		u32 v;

		v = readl_relaxed(rxw + min_off);
		v = (v & ~(3U << shift)) | (prof << shift);
		writel_relaxed(v, rxw + min_off);

		v = readl_relaxed(rxw + max_off);
		v = (v & ~(3U << shift)) | (prof << shift);
		writel_relaxed(v, rxw + max_off);
	}

	/* 3. Core 0 RX_FLOW_TABLE[wan_flow]: virtual_port=6, exception=1 for OMCI */
	rx_byte0 = (u8)((BCM6856_PORT_PON << 3) |
			((enable && is_omci) ? BIT(1) : 0U));
	writeb_relaxed(rx_byte0,
		       priv->bbh + BCM6856_BBH_RX_FLOW_TABLE +
		       (u32)wan_flow * 2U);
	writeb_relaxed(wan_flow,
		       priv->bbh + BCM6856_BBH_RX_FLOW_TABLE +
		       (u32)wan_flow * 2U + 1U);

	if (enable && is_omci) {
		WRITE_ONCE(priv->pon_omci_flow, wan_flow);
		WRITE_ONCE(priv->pon_omci_tcont, tcont_q);
		bcm6856_pon_tx_cfg_writeb_locked(priv, 2U, wan_flow);
		bcm6856_pon_tx_cfg_writeb_locked(priv, 5U, tcont_q);
	} else if (!enable && priv->pon_omci_flow == wan_flow) {
		WRITE_ONCE(priv->pon_omci_flow, 0xffU);
		bcm6856_pon_tx_cfg_writeb_locked(priv, 2U, 0xffU);
	}
	wmb();

	spin_unlock(&priv->tx_lock);
	spin_unlock_bh(&priv->hw_lock);
	mutex_unlock(&bcm6856_offload_lock);
	return 0;
}

static int bcm6856_do_pon_set_default_tx(u8 wan_flow, u8 tcont_q)
{
	struct bcm6856_xrdp_priv *priv;

	if (tcont_q >= BCM6856_PON_MAX_TCONTS)
		return -EINVAL;

	mutex_lock(&bcm6856_offload_lock);
	priv = g_bcm6856_xrdp_priv;
	if (!priv || !priv->bbh) {
		mutex_unlock(&bcm6856_offload_lock);
		return -ENODEV;
	}

	spin_lock_bh(&priv->tx_lock);
	WRITE_ONCE(priv->pon_def_flow, wan_flow);
	WRITE_ONCE(priv->pon_def_tcont, tcont_q);
	bcm6856_pon_tx_cfg_writeb_locked(priv, 0U, wan_flow);
	bcm6856_pon_tx_cfg_writeb_locked(priv, 1U, tcont_q);
	wmb();
	spin_unlock_bh(&priv->tx_lock);
	mutex_unlock(&bcm6856_offload_lock);
	return 0;
}

static int bcm6856_do_pon_flush_tcont(u8 tcont_q)
{
	struct bcm6856_xrdp_priv *priv;
	void __iomem *txw;
	unsigned long reg_flags;
	u32 delta, stable = 0, tries;
	u8 hw_seq, fp_cnt, hcnt;

	if (tcont_q >= BCM6856_PON_MAX_TCONTS)
		return -EINVAL;

	mutex_lock(&bcm6856_offload_lock);
	priv = g_bcm6856_xrdp_priv;
	if (!priv || !priv->xrdp || !priv->bbh || READ_ONCE(priv->stopping)) {
		mutex_unlock(&bcm6856_offload_lock);
		return -ENODEV;
	}

	txw = bcm6856_bbh_tx_wan_regs(priv);

	spin_lock_bh(&priv->tx_lock);
	/* FLUSHPKTS is Clear-On-Read; fold any prior delta into priv->pon_bbh */
	delta = readl_relaxed(txw + BCM6856_BBH_TX_DBG_FLUSHPKTS);
	if (delta) {
		spin_lock_irqsave(&bcm6856_xrdp_reg_lock, reg_flags);
		priv->pon_bbh.tx_flushpkts += delta;
		spin_unlock_irqrestore(&bcm6856_xrdp_reg_lock, reg_flags);
	}
	writel_relaxed(BIT(31) | (u32)tcont_q, txw + BCM6856_BBH_TX_WAN_FLUSH);
	wmb();

	/* Poll until BBH_TX_WAN finishes flushing queued PDs & auto-freeing FPM tokens */
	udelay(30);
	for (tries = 0; tries < 100U; tries++) {
		udelay(20);
		delta = readl_relaxed(txw + BCM6856_BBH_TX_DBG_FLUSHPKTS);
		if (delta == 0U) {
			if (++stable >= 2U)
				break;
		} else {
			spin_lock_irqsave(&bcm6856_xrdp_reg_lock, reg_flags);
			priv->pon_bbh.tx_flushpkts += delta;
			spin_unlock_irqrestore(&bcm6856_xrdp_reg_lock, reg_flags);
			stable = 0;
		}
	}

	writel_relaxed((u32)tcont_q, txw + BCM6856_BBH_TX_WAN_FLUSH);
	wmb();

	/* Resync per-T-CONT host TX counter to hardware seq so future TX never stalls */
	hw_seq = readb_relaxed(priv->bbh + BCM6856_BBH_WAN_TX_SEQ + tcont_q);
	fp_cnt = readb_relaxed(priv->bbh + BCM6856_BBH_WAN_FP_TX_CNT + tcont_q);
	hcnt = (u8)(hw_seq - fp_cnt);
	writeb_relaxed(hcnt, priv->bbh + BCM6856_BBH_WAN_HOST_TX_CNT + tcont_q);
	if (priv->tx_core1_active && priv->tx_c1_mem) {
		writeb_relaxed(hw_seq, priv->tx_c1_mem + BCM6856_C1_WAN_SEQ + tcont_q);
		writeb_relaxed(hcnt, priv->tx_c1_mem + BCM6856_C1_WAN_HOST_CNT + tcont_q);
	}
	wmb();
	spin_unlock_bh(&priv->tx_lock);
	mutex_unlock(&bcm6856_offload_lock);
	return 0;
}

static int bcm6856_do_pon_xmit_raw(const u8 *data, u32 len, u8 wan_flow, u8 tcont_q)
{
	struct bcm6856_xrdp_priv *priv;
	unsigned long reg_flags;
	u32 egress, w2, w1;
	int i;

	if (!data || !len || len > BCM6856_MAX_FRAME ||
	    tcont_q >= BCM6856_PON_MAX_TCONTS)
		return -EINVAL;

	spin_lock_irqsave(&bcm6856_xrdp_reg_lock, reg_flags);
	priv = g_bcm6856_xrdp_reg_priv;
	spin_unlock_irqrestore(&bcm6856_xrdp_reg_lock, reg_flags);
	if (!priv || !priv->bbh || !priv->xrdp)
		return -ENODEV;
	if (unlikely(READ_ONCE(priv->stopping) || !READ_ONCE(priv->pon_configured)))
		return -ENETDOWN;
	if (unlikely(READ_ONCE(priv->tx_pktgen_quiesced)))
		return -EBUSY;

	egress = 0x2eU | ((u32)tcont_q << 6);
	w2 = (u32)wan_flow << 18;
	w1 = 0x80000000U | (len & 0x3fffU);

	/*
	 * Primary path: FPM DDR token (exact bytes, NO 60B Ethernet padding so
	 * OMCI 44/48..1980B MIC stays intact; EPON callers pad >=60B themselves!)
	 * -> Core 1 Q7 (strict highest priority, isolated from data shaping!).
	 */
	if (likely(READ_ONCE(priv->fpm_tx_ready) && priv->fpm && priv->fpm_pool)) {
		u32 raw_tok = readl_relaxed(priv->fpm + BCM6856_FPM_ALLOC_POOL2);

		if (likely(raw_tok & BIT(31))) {
			u32 fpm_idx = (raw_tok >> 12) & 0xffffU;
			size_t fpm_off = (size_t)fpm_idx * BCM6856_FPM_CHUNK_SIZE;

			if (likely(fpm_off + 2048U <= priv->fpm_size)) {
				u8 *fpm_dst = (u8 *)priv->fpm_pool + fpm_off;

				memcpy(fpm_dst, data, len);
				dma_wmb();

				spin_lock_bh(&priv->tx_lock);
				if (likely(priv->tx_core1_active && priv->tx_c1_mem &&
					   priv->tx_c1_wakeup)) {
					const u8 q = 7U;
					u32 sidx = priv->tx_c1_prod[q] & 31U;
					void __iomem *slot = priv->tx_c1_mem + 0x0800U +
							     ((u32)q << 9) + (sidx << 4);

					bcm6856_tx_c1_drain_red_locked(priv);
					for (i = 0; i < 128; i++) {
						if (likely(bcm6856_be32_read(slot + 0x00) == 0))
							break;
						if (i == 0 || i == 64) {
							wmb();
							writel_relaxed(0U, priv->tx_c1_wakeup);
						}
						if (i < 64)
							cpu_relax();
						else
							udelay(2);
					}
					if (unlikely(i == 128)) {
						bcm6856_tx_flush_doorbell_locked(priv);
						priv->pon_tx_raw_drops++;
						spin_unlock_bh(&priv->tx_lock);
						bcm6856_fpm_free_token(priv, fpm_idx, len);
						return -EBUSY;
					}
					bcm6856_be32_write(egress, slot + 0x04);
					bcm6856_be32_write(w2, slot + 0x08);
					bcm6856_be32_write(fpm_idx, slot + 0x0c);
					dma_wmb();
					bcm6856_be32_write(w1, slot + 0x00);
					priv->tx_c1_prod[q] = (sidx + 1U) & 31U;
					priv->fpm_tx_pkts++;
					priv->pon_tx_raw_pkts++;
					priv->tx_doorbell_pending = 0;
					wmb();
					writel_relaxed(0U, priv->tx_c1_wakeup);
				} else if (likely(priv->tx_ring_active)) {
					u32 sidx = priv->tx_ring_prod &
						   (BCM6856_BBH_HOST_TX_ENTRIES - 1U);
					void __iomem *slot = priv->bbh +
							     BCM6856_BBH_HOST_TX_RING +
							     (sidx << 4);

					for (i = 0; i < 400; i++) {
						if (likely(bcm6856_be32_read(slot + 0x00) == 0))
							break;
						if (i == 0 || i == 100 || i == 250) {
							wmb();
							writel_relaxed(1U, priv->xrdp +
								       BCM6856_XRDP_QM_DOORBELL);
						}
						if (i < 100)
							cpu_relax();
						else
							udelay(2);
					}
					if (unlikely(i == 400)) {
						bcm6856_tx_flush_doorbell_locked(priv);
						priv->pon_tx_raw_drops++;
						spin_unlock_bh(&priv->tx_lock);
						bcm6856_fpm_free_token(priv, fpm_idx, len);
						return -EBUSY;
					}
					bcm6856_be32_write(egress, slot + 0x04);
					bcm6856_be32_write(w2, slot + 0x08);
					bcm6856_be32_write(fpm_idx, slot + 0x0c);
					dma_wmb();
					bcm6856_be32_write(w1, slot + 0x00);
					priv->tx_ring_prod =
						(sidx + 1U) &
						(BCM6856_BBH_HOST_TX_ENTRIES - 1U);
					priv->fpm_tx_pkts++;
					priv->pon_tx_raw_pkts++;
					priv->tx_doorbell_pending = 0;
					wmb();
					writel_relaxed(1U, priv->xrdp +
						       BCM6856_XRDP_QM_DOORBELL);
				} else {
					for (i = 0; i < 200; i++) {
						u8 hw_seq = readb_relaxed(
							priv->bbh + BCM6856_BBH_WAN_TX_SEQ +
							tcont_q);
						u8 sw_cnt = readb_relaxed(
							priv->bbh + BCM6856_BBH_WAN_HOST_TX_CNT +
							tcont_q);
						u8 fp_cnt = readb_relaxed(
							priv->bbh + BCM6856_BBH_WAN_FP_TX_CNT +
							tcont_q);
						u8 out = (u8)((sw_cnt + fp_cnt) - hw_seq);
						u16 hdr16 = bcm6856_be16_read(
							priv->bbh + BCM6856_BBH_TX_HDR_LEN16) &
							0x3fffU;
						if (hdr16 == 0 && out <= 6)
							break;
						if (i < 50)
							cpu_relax();
						else
							udelay(5);
					}
					if (unlikely(i == 200)) {
						bcm6856_tx_flush_doorbell_locked(priv);
						priv->pon_tx_raw_drops++;
						spin_unlock_bh(&priv->tx_lock);
						bcm6856_fpm_free_token(priv, fpm_idx, len);
						return -EBUSY;
					}
					for (i = 0; i < 32; i += 4)
						writel_relaxed(0U, priv->bbh +
							       BCM6856_BBH_TX_HDR + i);
					wmb();
					bcm6856_be32_write(fpm_idx,
							   priv->bbh + BCM6856_BBH_TX_HDR + 0x0c);
					bcm6856_be32_write(w2,
							   priv->bbh + BCM6856_BBH_TX_HDR + 0x08);
					bcm6856_be32_write(egress,
							   priv->bbh + BCM6856_BBH_TX_EGRESS);
					wmb();
					bcm6856_be32_write(w1,
							   priv->bbh + BCM6856_BBH_TX_HDR + 0x04);
					{
						u8 hc = readb_relaxed(
							priv->bbh + BCM6856_BBH_WAN_HOST_TX_CNT +
							tcont_q);
						writeb_relaxed((u8)(hc + 1U),
							       priv->bbh + BCM6856_BBH_WAN_HOST_TX_CNT +
							       tcont_q);
					}
					priv->fpm_tx_pkts++;
					priv->pon_tx_raw_pkts++;
					wmb();
					writel_relaxed(1U, priv->xrdp +
						       BCM6856_XRDP_QM_DOORBELL);
				}
				spin_unlock_bh(&priv->tx_lock);
				return 0;
			}
			bcm6856_fpm_free_token(priv, fpm_idx, len);
		}
		spin_lock_bh(&priv->tx_lock);
		priv->fpm_tx_alloc_fail++;
		priv->pon_tx_raw_drops++;
		spin_unlock_bh(&priv->tx_lock);
		return -ENOMEM;
	}

	return -ENODEV;
}

/*
 * Accumulate Clear-On-Read (RC) BBH_RX_WAN PM & BBH_TX_WAN DBG counters into
 * monotonic 64-bit shadows so concurrent readers (watchdog, hw_selftest,
 * ethtool -S pon0, debugfs wan_status) never race or wipe hardware counts.
 */
static void bcm6856_pon_sample_bbh_locked(struct bcm6856_xrdp_priv *priv)
{
	void __iomem *rxw = bcm6856_bbh_rx_wan_regs(priv);
	void __iomem *txw = bcm6856_bbh_tx_wan_regs(priv);
	struct bcm6856_pon_bbh_cnts *c = &priv->pon_bbh;

	c->rx_inpkt += readl_relaxed(rxw + BCM6856_BBH_RX_PM_INPKT);
	c->rx_inploam += readl_relaxed(rxw + BCM6856_BBH_RX_PM_INPLOAM);
	c->rx_tooshort += readl_relaxed(rxw + BCM6856_BBH_RX_PM_TOOSHORT);
	c->rx_toolong += readl_relaxed(rxw + BCM6856_BBH_RX_PM_TOOLONG);
	c->rx_crcerror += readl_relaxed(rxw + BCM6856_BBH_RX_PM_CRCERROR);
	c->rx_encrypterror += readl_relaxed(rxw + BCM6856_BBH_RX_PM_ENCRYPTERROR);
	c->rx_dispcong += readl_relaxed(rxw + BCM6856_BBH_RX_PM_DISPCONG);
	c->rx_dispcong_ploam += readl_relaxed(rxw + BCM6856_BBH_RX_PM_DISPCONGPLOAM);
	c->rx_nosbpmsbn += readl_relaxed(rxw + BCM6856_BBH_RX_PM_NOSBPMSBN);
	c->rx_nosbpmsbn_ploam += readl_relaxed(rxw + BCM6856_BBH_RX_PM_NOSBPMSBNPLOAM);
	c->rx_nosdmacd += readl_relaxed(rxw + BCM6856_BBH_RX_PM_NOSDMACD);
	c->rx_nosdmacd_ploam += readl_relaxed(rxw + BCM6856_BBH_RX_PM_NOSDMACDPLOAM);
	c->rx_epontyperror += readl_relaxed(rxw + BCM6856_BBH_RX_PM_EPONTYPERROR);
	c->rx_runterror += readl_relaxed(rxw + BCM6856_BBH_RX_PM_RUNTERROR);

	c->tx_ddrpd += readl_relaxed(txw + BCM6856_BBH_TX_DBG_DDRPD);
	c->tx_srampd += readl_relaxed(txw + BCM6856_BBH_TX_DBG_SRAMPD);
	c->tx_pddrop += readl_relaxed(txw + BCM6856_BBH_TX_DBG_PDDROP);
	c->tx_ddrpkt += readl_relaxed(txw + BCM6856_BBH_TX_DBG_DDRPKT);
	c->tx_srampkt += readl_relaxed(txw + BCM6856_BBH_TX_DBG_SRAMPKT);
	c->tx_ddrbyte += readl_relaxed(txw + BCM6856_BBH_TX_DBG_DDRBYTE);
	c->tx_srambyte += readl_relaxed(txw + BCM6856_BBH_TX_DBG_SRAMBYTE);
	c->tx_flushpkts += readl_relaxed(txw + BCM6856_BBH_TX_DBG_FLUSHPKTS);
	c->tx_lenerr += readl_relaxed(txw + BCM6856_BBH_TX_DBG_LENERR);
	c->tx_getnextnull += readl_relaxed(txw + BCM6856_BBH_TX_DBG_GETNEXTNULL);
}

void bcm6856_pon_sample_bbh_counters(struct bcm6856_xrdp_priv *priv,
				     struct bcm6856_pon_bbh_cnts *out)
{
	unsigned long flags;

	if (!priv || !priv->xrdp) {
		if (out)
			memset(out, 0, sizeof(*out));
		return;
	}
	spin_lock_irqsave(&bcm6856_xrdp_reg_lock, flags);
	bcm6856_pon_sample_bbh_locked(priv);
	if (out)
		*out = priv->pon_bbh;
	spin_unlock_irqrestore(&bcm6856_xrdp_reg_lock, flags);
}

static void bcm6856_do_pon_add_offload_rx(u64 pkts, u64 bytes)
{
	struct bcm6856_xrdp_priv *priv;
	struct bcm6856_port *port;
	unsigned long flags;

	if (!pkts && !bytes)
		return;

	spin_lock_irqsave(&bcm6856_xrdp_reg_lock, flags);
	priv = g_bcm6856_xrdp_reg_priv;
	port = priv ? priv->ports[BCM6856_PORT_PON] : NULL;
	if (port) {
		u64_stats_update_begin(&port->pon_offload_rx_stats.syncp);
		u64_stats_add(&port->pon_offload_rx_stats.rx_packets, pkts);
		u64_stats_add(&port->pon_offload_rx_stats.rx_bytes, bytes);
		u64_stats_update_end(&port->pon_offload_rx_stats.syncp);
	}
	spin_unlock_irqrestore(&bcm6856_xrdp_reg_lock, flags);
}

static int bcm6856_do_pon_get_stats(u32 *bbh_rx_in, u32 *bbh_rx_err,
				    u32 *bbh_tx_pkt, u32 *bbh_tx_drop)
{
	struct bcm6856_xrdp_priv *priv;
	struct bcm6856_pon_bbh_cnts *c;
	unsigned long flags;

	spin_lock_irqsave(&bcm6856_xrdp_reg_lock, flags);
	priv = g_bcm6856_xrdp_reg_priv;
	if (!priv || !priv->xrdp) {
		spin_unlock_irqrestore(&bcm6856_xrdp_reg_lock, flags);
		return -ENODEV;
	}
	bcm6856_pon_sample_bbh_locked(priv);
	c = &priv->pon_bbh;

	if (bbh_rx_in)
		*bbh_rx_in = (u32)c->rx_inpkt;
	if (bbh_rx_err)
		*bbh_rx_err = (u32)(c->rx_tooshort + c->rx_toolong +
				    c->rx_crcerror + c->rx_encrypterror +
				    c->rx_dispcong + c->rx_nosbpmsbn +
				    c->rx_nosdmacd + c->rx_epontyperror +
				    c->rx_runterror);
	if (bbh_tx_pkt)
		*bbh_tx_pkt = (u32)(c->tx_srampkt + c->tx_ddrpkt);
	if (bbh_tx_drop)
		*bbh_tx_drop = (u32)(c->tx_pddrop + c->tx_lenerr);
	spin_unlock_irqrestore(&bcm6856_xrdp_reg_lock, flags);
	return 0;
}

static int bcm6856_do_pon_get_bbh_diag(u32 *tx_ddr_pd, u32 *tx_sram_pd,
				       u32 *tx_flush, u32 *rx_cong,
				       u32 *rx_nosbpm)
{
	struct bcm6856_xrdp_priv *priv;
	struct bcm6856_pon_bbh_cnts *c;
	unsigned long flags;

	spin_lock_irqsave(&bcm6856_xrdp_reg_lock, flags);
	priv = g_bcm6856_xrdp_reg_priv;
	if (!priv || !priv->xrdp) {
		spin_unlock_irqrestore(&bcm6856_xrdp_reg_lock, flags);
		return -ENODEV;
	}
	bcm6856_pon_sample_bbh_locked(priv);
	c = &priv->pon_bbh;

	if (tx_ddr_pd)
		*tx_ddr_pd = (u32)c->tx_ddrpd;
	if (tx_sram_pd)
		*tx_sram_pd = (u32)c->tx_srampd;
	if (tx_flush)
		*tx_flush = (u32)c->tx_flushpkts;
	if (rx_cong)
		*rx_cong = (u32)(c->rx_dispcong + c->rx_dispcong_ploam);
	if (rx_nosbpm)
		*rx_nosbpm = (u32)(c->rx_nosbpmsbn + c->rx_nosbpmsbn_ploam);
	spin_unlock_irqrestore(&bcm6856_xrdp_reg_lock, flags);
	return 0;
}

static const struct bcm685xx_xrdp_backend_ops bcm6856_backend_ops = {
	.owner			= THIS_MODULE,
	.name			= "bcm6856_xrdp",
	.register_offload	= bcm6856_do_register_offload,
	.unregister_offload	= bcm6856_do_unregister_offload,
	.set_policer_mask	= bcm6856_do_set_policer_mask,
	.netdev_port_id		= bcm6856_do_netdev_port_id,
	.alloc_smac_idx		= bcm6856_do_alloc_smac_idx,
	.free_smac_idx		= bcm6856_do_free_smac_idx,
	.alloc_encap_idx	= bcm6856_do_alloc_encap_idx,
	.free_encap_idx		= bcm6856_do_free_encap_idx,
	.set_fastpath		= bcm6856_do_set_fastpath,
	.get_fpm_phys		= bcm6856_do_get_fpm_phys,
	.bpcm_read		= bcm6856_do_bpcm_read,
	.bpcm_write		= bcm6856_do_bpcm_write,
	.rnr_is_powered		= bcm6856_do_rnr_is_powered,
	.set_pinmux		= bcm6856_do_set_pinmux,
	.set_dispatch_mask	= bcm6856_do_set_dispatch_mask,
	.set_tx_core		= bcm6856_do_set_tx_core,
	.reclaim_tx_core	= bcm6856_do_reclaim_tx_core,
	.set_rx_dma_core	= bcm6856_do_set_rx_dma_core,
	.set_rx_rss_core	= bcm6856_do_set_rx_rss_core,
	.set_dpi_core		= bcm6856_do_set_dpi_core,
	.alloc_pktgen_buf	= bcm6856_do_alloc_pktgen_buf,
	.free_pktgen_buf	= bcm6856_do_free_pktgen_buf,
	.read_umac_tx_pkts	= bcm6856_do_read_umac_tx_pkts,
	.sync_host_tx_cnt	= bcm6856_do_sync_host_tx_cnt,
	.pktgen_tx_quiesce	= bcm6856_do_pktgen_tx_quiesce,
	.resync_host_tx_cnt	= bcm6856_do_resync_host_tx_cnt,
	.set_tcam_enabled	= bcm6856_do_set_tcam_enabled,
	.get_tcam_stats		= bcm6856_do_get_tcam_stats,
	.get_tcam_rule_hits	= bcm6856_do_get_tcam_rule_hits,
	.clear_tcam_rule_hits	= bcm6856_do_clear_tcam_rule_hits,
	.register_pon_ops	= bcm6856_do_register_pon_ops,
	.unregister_pon_ops	= bcm6856_do_unregister_pon_ops,
	.pon_configure		= bcm6856_do_pon_configure,
	.pon_set_link		= bcm6856_do_pon_set_link,
	.pon_cfg_flow		= bcm6856_do_pon_cfg_flow,
	.pon_set_default_tx	= bcm6856_do_pon_set_default_tx,
	.pon_flush_tcont	= bcm6856_do_pon_flush_tcont,
	.pon_xmit_raw		= bcm6856_do_pon_xmit_raw,
	.pon_get_stats		= bcm6856_do_pon_get_stats,
	.pon_get_bbh_diag	= bcm6856_do_pon_get_bbh_diag,
	.pon_add_offload_rx	= bcm6856_do_pon_add_offload_rx,
};

/* ------------------------------------------------------------------
 * ethtool_ops (live UNIMAC MIB / BBH_WAN counters + SBPM stats)
 * ------------------------------------------------------------------ */

static const char *const bcm6856_ethtool_stat_names[] = {
	"mib_rx_packets",
	"mib_rx_bytes",
	"mib_rx_multicast",
	"mib_rx_broadcast",
	"mib_rx_unicast",
	"mib_rx_good_packets",
	"mib_rx_fcs_errors",
	"mib_rx_pause",
	"mib_rx_align_errors",
	"mib_rx_oversize",
	"mib_rx_jabber",
	"mib_rx_mtu_errors",
	"mib_tx_packets",
	"mib_tx_bytes",
	"mib_tx_multicast",
	"mib_tx_broadcast",
	"mib_tx_unicast",
	"mib_tx_good_packets",
	"mib_tx_fcs_errors",
	"mib_tx_pause",
	"mib_tx_oversize",
	"mib_tx_jabber",
	"sbpm_alloc_ok",
	"sbpm_alloc_fail",
	"sbpm_link_fail",
	"sbpm_free_ok",
	"sbpm_free_nack",
	"sbpm_free_timeout",
	"sbpm_next_timeout",
};

static const char *const bcm6856_pon_ethtool_stat_names[] = {
	"bbh_rx_wan_inpkt",
	"bbh_rx_wan_inploam",
	"bbh_rx_wan_tooshort",
	"bbh_rx_wan_toolong",
	"bbh_rx_wan_crcerror",
	"bbh_rx_wan_encrypterror",
	"bbh_rx_wan_dispcong",
	"bbh_rx_wan_nosbpmsbn",
	"bbh_rx_wan_nosdmacd",
	"bbh_rx_wan_epontyperror",
	"bbh_rx_wan_runterror",
	"bbh_tx_wan_ddrpd",
	"bbh_tx_wan_srampd",
	"bbh_tx_wan_pddrop",
	"bbh_tx_wan_ddrpkt",
	"bbh_tx_wan_srampkt",
	"bbh_tx_wan_ddrbyte",
	"bbh_tx_wan_srambyte",
	"bbh_tx_wan_flushpkts",
	"bbh_tx_wan_lenerr",
	"bbh_tx_wan_getnextnull",
	"sw_pon_rx_ploam",
	"sw_pon_rx_omci",
	"sw_pon_rx_oam",
	"sw_pon_tx_raw",
	"sw_pon_tx_raw_drops",
	"sbpm_alloc_ok",
	"sbpm_alloc_fail",
	"sbpm_free_ok",
};

static void bcm6856_get_drvinfo(struct net_device *ndev,
				struct ethtool_drvinfo *info)
{
	strscpy(info->driver, BCM6856_DRV_NAME, sizeof(info->driver));
	strscpy(info->version, BCM6856_DRV_VERSION, sizeof(info->version));
	strscpy(info->bus_info, dev_name(ndev->dev.parent),
		sizeof(info->bus_info));
}

static int bcm6856_get_link_ksettings(struct net_device *ndev,
				      struct ethtool_link_ksettings *cmd)
{
	struct bcm6856_port *port = netdev_priv(ndev);

	if (port->is_pon) {
		memset(&cmd->base, 0, sizeof(cmd->base));
		ethtool_link_ksettings_zero_link_mode(cmd, supported);
		ethtool_link_ksettings_zero_link_mode(cmd, advertising);
		ethtool_link_ksettings_add_link_mode(cmd, supported, FIBRE);
		ethtool_link_ksettings_add_link_mode(cmd, supported, 1000baseX_Full);
		ethtool_link_ksettings_add_link_mode(cmd, supported, 2500baseX_Full);
		ethtool_link_ksettings_add_link_mode(cmd, supported, 10000baseT_Full);
		cmd->base.port = PORT_FIBRE;
		cmd->base.autoneg = AUTONEG_DISABLE;
		if (READ_ONCE(port->link)) {
			cmd->base.speed = port->speed;
			cmd->base.duplex = DUPLEX_FULL;
		} else {
			cmd->base.speed = SPEED_UNKNOWN;
			cmd->base.duplex = DUPLEX_UNKNOWN;
		}
		return 0;
	}

	return phy_ethtool_get_link_ksettings(ndev, cmd);
}

static int bcm6856_set_link_ksettings(struct net_device *ndev,
				      const struct ethtool_link_ksettings *cmd)
{
	struct bcm6856_port *port = netdev_priv(ndev);

	if (port->is_pon)
		return -EOPNOTSUPP;
	return phy_ethtool_set_link_ksettings(ndev, cmd);
}

static int bcm6856_get_sset_count(struct net_device *ndev, int sset)
{
	struct bcm6856_port *port = netdev_priv(ndev);

	if (sset == ETH_SS_STATS)
		return port->is_pon ?
		       ARRAY_SIZE(bcm6856_pon_ethtool_stat_names) :
		       ARRAY_SIZE(bcm6856_ethtool_stat_names);
	return -EOPNOTSUPP;
}

static void bcm6856_get_strings(struct net_device *ndev, u32 stringset, u8 *data)
{
	struct bcm6856_port *port = netdev_priv(ndev);
	int i;

	if (stringset != ETH_SS_STATS)
		return;

	if (port->is_pon) {
		for (i = 0; i < ARRAY_SIZE(bcm6856_pon_ethtool_stat_names); i++)
			ethtool_puts(&data, bcm6856_pon_ethtool_stat_names[i]);
		return;
	}

	for (i = 0; i < ARRAY_SIZE(bcm6856_ethtool_stat_names); i++)
		ethtool_puts(&data, bcm6856_ethtool_stat_names[i]);
}

static void bcm6856_get_ethtool_stats(struct net_device *ndev,
				      struct ethtool_stats *stats, u64 *data)
{
	struct bcm6856_port *port = netdev_priv(ndev);
	struct bcm6856_xrdp_priv *priv = port->priv;
	struct bcm6856_sbpm_stats st;
	int i = 0;

	spin_lock_bh(&priv->hw_lock);
	st = priv->sbpm_stats;
	spin_unlock_bh(&priv->hw_lock);

	if (port->is_pon) {
		struct bcm6856_pon_bbh_cnts c;

		bcm6856_pon_sample_bbh_counters(priv, &c);
		data[i++] = c.rx_inpkt;
		data[i++] = c.rx_inploam;
		data[i++] = c.rx_tooshort;
		data[i++] = c.rx_toolong;
		data[i++] = c.rx_crcerror;
		data[i++] = c.rx_encrypterror;
		data[i++] = c.rx_dispcong;
		data[i++] = c.rx_nosbpmsbn;
		data[i++] = c.rx_nosdmacd;
		data[i++] = c.rx_epontyperror;
		data[i++] = c.rx_runterror;
		data[i++] = c.tx_ddrpd;
		data[i++] = c.tx_srampd;
		data[i++] = c.tx_pddrop;
		data[i++] = c.tx_ddrpkt;
		data[i++] = c.tx_srampkt;
		data[i++] = c.tx_ddrbyte;
		data[i++] = c.tx_srambyte;
		data[i++] = c.tx_flushpkts;
		data[i++] = c.tx_lenerr;
		data[i++] = c.tx_getnextnull;
		data[i++] = priv->pon_rx_ploam;
		data[i++] = priv->pon_rx_omci;
		data[i++] = priv->pon_rx_oam;
		data[i++] = priv->pon_tx_raw_pkts;
		data[i++] = priv->pon_tx_raw_drops;
		data[i++] = st.alloc_ok;
		data[i++] = st.alloc_fail;
		data[i++] = st.free_ok;
		return;
	}

	{
		u64 mib[BCM6856_MIB_CNT_NUM];
		int k;

		bcm6856_port_sync_mib(port, false, mib);
		for (k = 0; k < BCM6856_MIB_CNT_NUM; k++)
			data[i++] = mib[k];
		data[i++] = st.alloc_ok;
		data[i++] = st.alloc_fail;
		data[i++] = st.link_fail;
		data[i++] = st.free_ok;
		data[i++] = st.free_nack;
		data[i++] = st.free_timeout;
		data[i++] = st.next_timeout;
	}
}

static const struct ethtool_ops bcm6856_ethtool_ops = {
	.get_drvinfo		= bcm6856_get_drvinfo,
	.get_link		= ethtool_op_get_link,
	.get_link_ksettings	= bcm6856_get_link_ksettings,
	.set_link_ksettings	= bcm6856_set_link_ksettings,
	.get_sset_count		= bcm6856_get_sset_count,
	.get_strings		= bcm6856_get_strings,
	.get_ethtool_stats	= bcm6856_get_ethtool_stats,
};

/* ------------------------------------------------------------------
 * Port registration & DT parsing
 * ------------------------------------------------------------------ */

static void bcm6856_assign_port_mac(struct bcm6856_port *port)
{
	struct bcm6856_xrdp_priv *priv = port->priv;
	u8 mac[ETH_ALEN];

	if (port->np && !of_get_mac_address(port->np, mac) &&
	    is_valid_ether_addr(mac)) {
		eth_hw_addr_set(port->ndev, mac);
		return;
	}

	if (priv->has_base_mac) {
		memcpy(mac, priv->base_mac, ETH_ALEN);
		eth_addr_add(mac, port->mac_inc);
		if (is_valid_ether_addr(mac)) {
			eth_hw_addr_set(port->ndev, mac);
			return;
		}
	}

	eth_hw_addr_random(port->ndev);
}

static int bcm6856_check_nvmem_mac_defer(struct device *dev)
{
	struct device_node *ports_np, *child;
	u8 mac[ETH_ALEN];
	int ret;

	ret = of_get_mac_address(dev->of_node, mac);
	if (ret == -EPROBE_DEFER)
		return dev_err_probe(dev, ret,
				     "waiting for nvmem MAC cell\n");

	ports_np = of_get_child_by_name(dev->of_node, "ports");
	if (!ports_np)
		return 0;

	for_each_available_child_of_node(ports_np, child) {
		ret = of_get_mac_address(child, mac);
		if (ret == -EPROBE_DEFER) {
			of_node_put(child);
			of_node_put(ports_np);
			return dev_err_probe(dev, ret,
					     "waiting for nvmem MAC cell on %pOFn\n",
					     child);
		}
	}
	of_node_put(ports_np);
	return 0;
}

static struct device_node *bcm6856_find_phy_node(struct bcm6856_xrdp_priv *priv,
						 struct device_node *port_np,
						 u32 phy_addr)
{
	struct device_node *phy_np;
	struct mii_bus *bus;
	struct phy_device *phydev;

	if (port_np) {
		phy_np = of_parse_phandle(port_np, "phy-handle", 0);
		if (phy_np)
			return phy_np;
	}

	bus = (priv->mdio.ext_mii_bus &&
	       (priv->mdio.ext_phy_mask & BIT(phy_addr & 0x1fU))) ?
	      priv->mdio.ext_mii_bus : priv->mdio.mii_bus;
	if (!bus)
		return NULL;

	phydev = mdiobus_get_phy(bus, phy_addr);
	if (phydev && phydev->mdio.dev.of_node) {
		of_node_get(phydev->mdio.dev.of_node);
		return phydev->mdio.dev.of_node;
	}

	return NULL;
}

static int bcm6856_register_port(struct bcm6856_xrdp_priv *priv,
				 const struct bcm6856_port_def *def,
				 struct device_node *port_np)
{
	struct net_device *ndev;
	struct bcm6856_port *port;
	int ret;

	if (def->port_id >= BCM6856_MAX_PORTS || priv->ports[def->port_id])
		return -EINVAL;

	ndev = devm_alloc_etherdev(priv->dev, sizeof(*port));
	if (!ndev)
		return -ENOMEM;

	SET_NETDEV_DEV(ndev, priv->dev);
	if (def->label && *def->label)
		strscpy(ndev->name, def->label, sizeof(ndev->name));
	else
		strscpy(ndev->name, "eth%d", sizeof(ndev->name));

	ndev->netdev_ops = &bcm6856_netdev_ops;
	ndev->ethtool_ops = &bcm6856_ethtool_ops;
	ndev->features |= NETIF_F_HW_TC | NETIF_F_SG | NETIF_F_RXCSUM;
	ndev->hw_features |= NETIF_F_HW_TC | NETIF_F_SG | NETIF_F_RXCSUM;
	ndev->vlan_features |= NETIF_F_HW_TC | NETIF_F_SG | NETIF_F_RXCSUM;
	ndev->min_mtu = ETH_MIN_MTU;
	ndev->max_mtu = BCM6856_UMAC_MAX_PKT_VLAN - VLAN_ETH_HLEN - ETH_FCS_LEN;

	port = netdev_priv(ndev);
	port->priv = priv;
	port->ndev = ndev;
	port->np = port_np;
	if (port_np)
		of_node_get(port_np);
	port->port_id = def->port_id;
	port->phy_addr = def->phy_addr;
	port->mac_inc = def->mac_inc;
	port->phy_mode = def->mode;
	port->is_2p5g = def->is_2p5g;
	u64_stats_init(&port->rx_stats.syncp);
	u64_stats_init(&port->tx_stats.syncp);
	u64_stats_init(&port->rx_q1_stats.syncp);
	u64_stats_init(&port->pon_offload_rx_stats.syncp);
	spin_lock_init(&port->mib_lock);

	port->phy_np = bcm6856_find_phy_node(priv, port_np, def->phy_addr);
	if (!port->phy_np)
		dev_warn(priv->dev,
			 "port %u (%s): no DT PHY node for MDIO addr %u\n",
			 def->port_id, ndev->name, def->phy_addr);

	bcm6856_assign_port_mac(port);
	bcm6856_unimac_init(priv, def->port_id);
	bcm6856_unimac_set_mac(priv, def->port_id, ndev->dev_addr);
	bcm6856_port_sync_mib(port, true, NULL);

	ret = register_netdev(ndev);
	if (ret) {
		of_node_put(port->phy_np);
		of_node_put(port->np);
		return ret;
	}

	priv->ports[def->port_id] = port;
	priv->active_port_mask |= BIT(def->port_id);

	dev_info(priv->dev, "%s: port %u, PHY addr %u, mode %s, MAC %pM\n",
		 ndev->name, port->port_id, port->phy_addr,
		 phy_modes(port->phy_mode), ndev->dev_addr);
	return 0;
}

static int bcm6856_register_ports(struct bcm6856_xrdp_priv *priv)
{
	struct device_node *ports_np, *child;
	int i, count = 0, ret;

	ports_np = of_get_child_by_name(priv->dev->of_node, "ports");
	if (ports_np) {
		for_each_available_child_of_node(ports_np, child) {
			struct bcm6856_port_def def = { 0 };
			const char *label = NULL;

			ret = of_property_read_u32(child, "reg", &def.port_id);
			if (ret) {
				of_node_put(child);
				of_node_put(ports_np);
				return ret;
			}
			of_property_read_string(child, "label", &label);
			def.label = label;
			of_property_read_u32(child, "brcm,mac-increment",
					     &def.mac_inc);
			def.is_2p5g = (def.port_id == BCM6856_PORT_WAN_2P5G);
			def.phy_addr = def.is_2p5g ? BCM6856_YT8821_MDIO_ADDR :
						     (def.port_id + 1U);
			of_property_read_u32(child, "brcm,phy-addr",
					     &def.phy_addr);

			ret = of_get_phy_mode(child, &def.mode);
			if (ret)
				def.mode = def.is_2p5g ?
					   PHY_INTERFACE_MODE_SGMII :
					   PHY_INTERFACE_MODE_GMII;

			ret = bcm6856_register_port(priv, &def, child);
			if (ret) {
				of_node_put(child);
				of_node_put(ports_np);
				return ret;
			}
			count++;
		}
		of_node_put(ports_np);
	}

	if (!count) {
		for (i = 0; i < ARRAY_SIZE(bcm6856_default_ports); i++) {
			ret = bcm6856_register_port(priv,
						    &bcm6856_default_ports[i],
						    NULL);
			if (ret)
				return ret;
		}
	}

	return 0;
}

static int bcm6856_register_pon_port(struct bcm6856_xrdp_priv *priv)
{
	struct net_device *ndev;
	struct bcm6856_port *port;
	u8 mac[ETH_ALEN];
	int ret;

	if (priv->ports[BCM6856_PORT_PON])
		return 0;

	ndev = devm_alloc_etherdev(priv->dev, sizeof(*port));
	if (!ndev)
		return -ENOMEM;

	SET_NETDEV_DEV(ndev, priv->dev);
	strscpy(ndev->name, "pon0", sizeof(ndev->name));

	ndev->netdev_ops = &bcm6856_netdev_ops;
	ndev->ethtool_ops = &bcm6856_ethtool_ops;
	ndev->features |= NETIF_F_HW_TC | NETIF_F_SG | NETIF_F_RXCSUM;
	/* R-NETDEV-01: keep NETIF_F_GRO_FRAGLIST (rx-gro-list) OFF by default */
	ndev->features &= ~NETIF_F_GRO_FRAGLIST;
	ndev->hw_features |= NETIF_F_HW_TC | NETIF_F_SG | NETIF_F_RXCSUM |
			     NETIF_F_GRO_FRAGLIST;
	ndev->vlan_features |= NETIF_F_HW_TC | NETIF_F_SG | NETIF_F_RXCSUM;
	ndev->min_mtu = ETH_MIN_MTU;
	ndev->max_mtu = BCM6856_PON_MAX_MTU - VLAN_ETH_HLEN;

	port = netdev_priv(ndev);
	port->priv = priv;
	port->ndev = ndev;
	port->port_id = BCM6856_PORT_PON;
	port->mac_inc = BCM6856_PORT_PON;
	port->is_pon = true;
	port->link = 0;
	port->speed = SPEED_UNKNOWN;
	port->duplex = DUPLEX_UNKNOWN;
	u64_stats_init(&port->rx_stats.syncp);
	u64_stats_init(&port->tx_stats.syncp);
	u64_stats_init(&port->rx_q1_stats.syncp);
	u64_stats_init(&port->pon_offload_rx_stats.syncp);
	spin_lock_init(&port->mib_lock);

	/* Deterministic MAC: base_mac + 6 -> eth0 + 6 -> locally administered fallback */
	if (priv->has_base_mac) {
		memcpy(mac, priv->base_mac, ETH_ALEN);
		eth_addr_add(mac, BCM6856_PORT_PON);
	} else if (priv->ports[BCM6856_PORT_WAN_2P5G] &&
		   is_valid_ether_addr(priv->ports[BCM6856_PORT_WAN_2P5G]->ndev->dev_addr)) {
		memcpy(mac, priv->ports[BCM6856_PORT_WAN_2P5G]->ndev->dev_addr,
		       ETH_ALEN);
		eth_addr_add(mac, BCM6856_PORT_PON);
	} else {
		mac[0] = 0x02;
		mac[1] = 0x68;
		mac[2] = 0x56;
		mac[3] = 0x00;
		mac[4] = 0x00;
		mac[5] = BCM6856_PORT_PON;
	}
	if (!is_valid_ether_addr(mac)) {
		mac[0] = (mac[0] & 0xfeU) | 0x02U;
		if (!is_valid_ether_addr(mac)) {
			mac[0] = 0x02;
			mac[1] = 0x68;
			mac[2] = 0x56;
			mac[3] = 0x00;
			mac[4] = 0x00;
			mac[5] = BCM6856_PORT_PON;
		}
	}
	eth_hw_addr_set(ndev, mac);

	/* Program Core 0 PORT_SMAC_TBL[6] (0x0270) without touching UNIMAC */
	bcm6856_unimac_set_mac(priv, BCM6856_PORT_PON, ndev->dev_addr);

	ret = register_netdev(ndev);
	if (ret)
		return ret;

	/*
	 * R-NETDEV-01: ImmortalWrt Linux 6.18 includes NETIF_F_GRO_FRAGLIST in
	 * NETIF_F_SOFT_FEATURES which register_netdev() forces ON; clear it
	 * post-registration so rx-gro-list is strictly OFF by default while
	 * remaining toggleable in hw_features.
	 */
	rtnl_lock();
	ndev->wanted_features &= ~NETIF_F_GRO_FRAGLIST;
	netdev_update_features(ndev);
	rtnl_unlock();

	netif_carrier_off(ndev);

	priv->ports[BCM6856_PORT_PON] = port;
	priv->active_port_mask |= BIT(BCM6856_PORT_PON);

	dev_info(priv->dev, "%s: port %u (PON WAN), max_mtu=%u, MAC %pM\n",
		 ndev->name, port->port_id, ndev->max_mtu, ndev->dev_addr);
	return 0;
}

static void bcm6856_unregister_ports(struct bcm6856_xrdp_priv *priv)
{
	int i;

	for (i = 0; i < BCM6856_MAX_PORTS; i++) {
		struct bcm6856_port *port = priv->ports[i];

		if (!port)
			continue;
		unregister_netdev(port->ndev);
		of_node_put(port->phy_np);
		of_node_put(port->np);
		priv->ports[i] = NULL;
	}
	priv->active_port_mask = 0;
}

static void __iomem *bcm6856_map_named_or_phys(struct platform_device *pdev,
					       const char *name,
					       phys_addr_t phys, size_t size,
					       bool wc)
{
	struct resource *res;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, name);
	if (res) {
		phys = res->start;
		size = resource_size(res);
	}

	if (wc)
		return devm_ioremap_wc(&pdev->dev, phys, size);
	return devm_ioremap(&pdev->dev, phys, size);
}

/* ------------------------------------------------------------------
 * Phase A: 32 MiB FPM DDR TX pool + BBH_TX_LAN hardware auto-free
 * ------------------------------------------------------------------ */

static void bcm6856_fpm_init(struct bcm6856_xrdp_priv *priv)
{
	struct device_node *rmem_np;
	struct reserved_mem *rmem;
	void __iomem *bbh_tx;
	u32 ctl, ddr_cfg, avail;
	int tmo = 50000;

	rmem_np = of_parse_phandle(priv->dev->of_node, "memory-region", 0);
	if (!rmem_np) {
		dev_info(priv->dev,
			 "no rdp_fpm memory-region in DT; using SBPM host TX\n");
		return;
	}

	rmem = of_reserved_mem_lookup(rmem_np);
	of_node_put(rmem_np);
	if (!rmem) {
		dev_warn(priv->dev,
			 "rdp_fpm reserved_mem lookup failed; using SBPM host TX\n");
		return;
	}

	if (rmem->size < BCM6856_FPM_MIN_POOL_SIZE ||
	    (rmem->base & 0x1fffffULL)) {
		dev_warn(priv->dev,
			 "rdp_fpm region %pa (%pa) invalid (need >= 32 MiB, 2 MiB aligned)\n",
			 &rmem->base, &rmem->size);
		return;
	}

	priv->fpm_pool = devm_memremap(priv->dev, rmem->base, rmem->size,
				       MEMREMAP_WC);
	if (IS_ERR(priv->fpm_pool)) {
		dev_warn(priv->dev, "devm_memremap(rdp_fpm) failed: %ld\n",
			 PTR_ERR(priv->fpm_pool));
		priv->fpm_pool = NULL;
		return;
	}

	priv->fpm = devm_ioremap(priv->dev, BCM6856_PHYS_FPM,
				 BCM6856_DIAG_BLOCK_SIZE);
	if (!priv->fpm) {
		dev_warn(priv->dev, "failed to map FPM MMIO (0x%lx)\n",
			 BCM6856_PHYS_FPM);
		priv->fpm_pool = NULL;
		return;
	}

	ctl = readl_relaxed(priv->fpm + BCM6856_FPM_CTL);
	if (!(ctl & BCM6856_FPM_CTL_POOL1_EN)) {
		writel_relaxed((0x21b8U << 16) | 0x1f81U,
			       priv->fpm + BCM6856_FPM_XON_XOFF);
		writel_relaxed(ctl | BCM6856_FPM_CTL_INIT_MEM,
			       priv->fpm + BCM6856_FPM_CTL);
		wmb();
		while ((readl_relaxed(priv->fpm + BCM6856_FPM_CTL) &
			BCM6856_FPM_CTL_INIT_MEM) && --tmo)
			udelay(10);
		if (!tmo) {
			dev_warn(priv->dev, "FPM INIT_MEM timeout\n");
			return;
		}
		writel_relaxed(readl_relaxed(priv->fpm + BCM6856_FPM_CTL) |
			       BCM6856_FPM_CTL_POOL1_EN,
			       priv->fpm + BCM6856_FPM_CTL);
		writel_relaxed(0x7fffU, priv->fpm + BCM6856_FPM_INTR_STS);
		writel_relaxed(0x0000U, priv->fpm + BCM6856_FPM_INTR_MSK);
		wmb();
	}

	avail = readl_relaxed(priv->fpm + BCM6856_FPM_STAT2) & 0x3ffffU;
	if (avail < 1024U) {
		dev_warn(priv->dev,
			 "FPM Pool 1 low tokens (%u); keeping SBPM host TX\n",
			 avail);
		return;
	}

	/* Configure BBH_TX_LAN DDR base to rdp_fpm pool with 512 B base chunks */
	bbh_tx = priv->xrdp + BCM6856_XRDP_BBH_TX_LAN;
	ddr_cfg = readl_relaxed(bbh_tx + BCM6856_BBH_TX_DDR_CFG);
	writel_relaxed((ddr_cfg & ~0x7U) | 0x1U,
		       bbh_tx + BCM6856_BBH_TX_DDR_CFG);
	writel_relaxed(lower_32_bits(rmem->base),
		       bbh_tx + BCM6856_BBH_TX_DDRTMBASEL0);
	writel_relaxed(lower_32_bits(rmem->base),
		       bbh_tx + BCM6856_BBH_TX_DDRTMBASEL1);
	writel_relaxed(upper_32_bits(rmem->base),
		       bbh_tx + BCM6856_BBH_TX_DDRTMBASEH0);
	writel_relaxed(upper_32_bits(rmem->base),
		       bbh_tx + BCM6856_BBH_TX_DDRTMBASEH1);
	wmb();

	priv->fpm_phys = rmem->base;
	priv->fpm_size = rmem->size;
	priv->fpm_tx_ready = true;
	dev_info(priv->dev,
		 "FPM 32 MiB DDR TX ready (phys=%pa, size=%zu MiB, tokens=%u, bufsize=512B)\n",
		 &priv->fpm_phys, priv->fpm_size >> 20, avail);
}

/* ------------------------------------------------------------------
 * platform_driver probe / remove
 * ------------------------------------------------------------------ */

static int bcm6856_xrdp_probe(struct platform_device *pdev)
{
	struct bcm6856_xrdp_priv *priv;
	struct device_node *mdio_np = NULL, *mdio_int_np = NULL, *mdio_ext_np = NULL;
	u32 core0_ctrl, core0_pc;
	int i, ret;

	/*
	 * Defer cleanly before touching hardware or PHYs if ubi-volume-factory
	 * has not yet registered its base_mac nvmem cell provider.
	 */
	ret = bcm6856_check_nvmem_mac_defer(&pdev->dev);
	if (ret)
		return ret;

	priv = devm_kzalloc(&pdev->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = &pdev->dev;
	priv->pdev = pdev;
	priv->fp_policy_flags = BCM6856_FP_POLICY_DEFAULT;
	priv->pon_omci_flow = 0xffU;
	spin_lock_init(&priv->hw_lock);
	spin_lock_init(&priv->tx_lock);
	spin_lock_init(&priv->ier_lock);
	spin_lock_init(&priv->dpi_lock);
	mutex_init(&priv->state_lock);
	mutex_init(&priv->sgmii_lock);
	platform_set_drvdata(pdev, priv);

	/* Map core MMIO windows */
	priv->xrdp = bcm6856_map_named_or_phys(pdev, "xrdp",
					       BCM6856_PHYS_XRDP,
					       BCM6856_SIZE_XRDP, false);
	priv->bbh = bcm6856_map_named_or_phys(pdev, "bbh",
					      BCM6856_PHYS_BBH,
					      BCM6856_SIZE_BBH, false);
	/* SBPM packet SRAM must be Normal-NC (WC) for safe memcpy_toio/fromio */
	priv->sbpm_buf = bcm6856_map_named_or_phys(pdev, "sbpm-buf",
						   BCM6856_PHYS_SBPM_BUF,
						   BCM6856_SIZE_SBPM_BUF, true);
	priv->bpcm = bcm6856_map_named_or_phys(pdev, "bpcm",
					       BCM6856_PHYS_BPCM,
					       BCM6856_SIZE_BPCM, false);
	priv->gpio = bcm6856_map_named_or_phys(pdev, "gpio",
					       BCM6856_PHYS_GPIO,
					       BCM6856_SIZE_GPIO, false);
	priv->mdio.base = bcm6856_map_named_or_phys(pdev, "mdio5",
						    BCM6856_PHYS_MDIO5,
						    BCM6856_SIZE_MDIO5, false);
	priv->mdio.aux = bcm6856_map_named_or_phys(pdev, "mdio5-aux",
						   BCM6856_PHYS_MDIO5_AUX,
						   BCM6856_SIZE_MDIO5_AUX,
						   false);

	if (!priv->xrdp || !priv->bbh || !priv->sbpm_buf ||
	    !priv->mdio.base || !priv->mdio.aux) {
		dev_err(&pdev->dev, "failed to map required XRDP MMIO windows\n");
		return -ENOMEM;
	}

	/* Pinmux for MDIO5 (60/61 func 3), GPIO 23, LEDs, optional I2C0 */
	bcm6856_pinmux_init(priv);

	/* Mask & clear UBUS_SLV host RX IRQs (Q0 & Q1) before enabling FPM / Core 0 */
	bcm6856_ier_update(priv, 0U, BIT(0) | BIT(1));
	writel_relaxed(BIT(0) | BIT(1), priv->xrdp + BCM6856_XRDP_UBUS_SLV_ISR);
	wmb();

	/* Initialize optional 32 MiB FPM DDR TX pool + BBH_TX_LAN auto-free */
	bcm6856_fpm_init(priv);

	/* Detect whether XRDP Core 0 is already running from U-Boot */
	core0_ctrl = readl_relaxed(priv->xrdp + BCM6856_XRDP_RNR_REGS +
				   BCM6856_RNR_CFG_GLOBAL_CTRL);
	core0_pc = readl_relaxed(priv->xrdp + BCM6856_XRDP_RNR_REGS +
				 BCM6856_RNR_CFG_PC_STS);

	strscpy(priv->fw_source, "none", sizeof(priv->fw_source));
	if ((core0_ctrl & BIT(0)) && !load_rnr_fw) {
		priv->attached_running = true;
		strscpy(priv->fw_source, "uboot-handoff",
			sizeof(priv->fw_source));
		dev_info(&pdev->dev,
			 "XRDP Core 0 active (ctrl=0x%08x pc=0x%08x); attaching cleanly without reset\n",
			 core0_ctrl, core0_pc);
		spin_lock_bh(&priv->hw_lock);
		ret = bcm6856_bbh_rx_flush(priv);
		spin_unlock_bh(&priv->hw_lock);
		if (ret)
			dev_info(&pdev->dev,
				 "flushed %d stale BBH RX SBPM chains\n", ret);
	} else {
		ret = bcm6856_xrdp_load_rnr_fw(priv);
		if (ret)
			return ret;
	}

	/* Sync BBH TX completion sequence numbers for LAN port slots 0..5 */
	for (i = 0; i < 8; i++)
		writeb_relaxed(0, priv->bbh + BCM6856_BBH_FP_TX_CNT + i);
	for (i = 0; i < BCM6856_MAX_LAN_PORTS; i++) {
		priv->tx_seq[i] = readb_relaxed(priv->bbh +
						BCM6856_BBH_TX_SEQ + i);
		writeb_relaxed(priv->tx_seq[i],
			       priv->bbh + BCM6856_BBH_HOST_TX_CNT + i);
	}
	priv->tx_seq[BCM6856_PORT_PON] = 0;
	writeb_relaxed(0, priv->bbh + BCM6856_BBH_HOST_TX_CNT + BCM6856_PORT_PON);
	wmb();

	mutex_lock(&bcm6856_offload_lock);
	g_bcm6856_xrdp_priv = priv;
	mutex_unlock(&bcm6856_offload_lock);

	{
		unsigned long reg_flags;

		spin_lock_irqsave(&bcm6856_xrdp_reg_lock, reg_flags);
		g_bcm6856_xrdp_reg_priv = priv;
		spin_unlock_irqrestore(&bcm6856_xrdp_reg_lock, reg_flags);
	}
	bcm685xx_xrdp_register_backend(&bcm6856_backend_ops);

	/* Read optional factory base MAC via nvmem-cells / DT */
	if (!of_get_mac_address(pdev->dev.of_node, priv->base_mac) &&
	    is_valid_ether_addr(priv->base_mac)) {
		priv->has_base_mac = true;
		dev_info(&pdev->dev, "factory base MAC: %pM\n", priv->base_mac);
	}

	/* Bring up internal QEGPHY (ports 0..2) and WAN SGMIIPLUS2 (port 5) */
	bcm6856_qegphy_power_init(priv);

	mdio_np = of_get_child_by_name(pdev->dev.of_node, "mdio");
	mdio_int_np = of_get_child_by_name(pdev->dev.of_node, "mdio-int");
	mdio_ext_np = of_get_child_by_name(pdev->dev.of_node, "mdio-ext");
	if (!bcm6856_yt8821_dt_has_reset_gpio(mdio_ext_np ? mdio_ext_np : mdio_np))
		bcm6856_yt8821_mmio_reset(priv);

	/* Initialize MDIO5 bus(es) + probe DT PHYs (defer cleanly if gpio0 busy) */
	ret = bcm6856_mdio5_init(priv, mdio_np, mdio_int_np, mdio_ext_np);
	of_node_put(mdio_ext_np);
	of_node_put(mdio_int_np);
	of_node_put(mdio_np);
	if (ret)
		goto err_clear_priv;

	/* Apply EGPHY RDB tuning for internal LAN ports (MDIO 1..3) */
	for (i = 1; i <= 3; i++)
		bcm6856_egphy_init(priv, i);

	/* Power & lock internal SGMIIPLUS2 SerDes (MDIO 6) */
	(void)bcm6856_sgmii_init(priv);

	/* Shared NAPI Q0 (CPU 0 / GIC_SPI 128) + RSS NAPI Q1 (CPU 1 / GIC_SPI 129) */
	priv->napi_dev = alloc_netdev_dummy(0);
	if (!priv->napi_dev) {
		ret = -ENOMEM;
		goto err_mdio;
	}
	netif_napi_add(priv->napi_dev, &priv->rx_napi, bcm6856_rx_poll);
	priv->napi_dev1 = alloc_netdev_dummy(0);
	if (!priv->napi_dev1) {
		ret = -ENOMEM;
		goto err_napi0;
	}
	netif_napi_add(priv->napi_dev1, &priv->rx_napi1, bcm6856_rx_poll_q1);
	priv->poll_interval_ns = BCM6856_POLL_FAST_NS;
	hrtimer_setup(&priv->rx_timer, bcm6856_rx_timer_cb,
		      CLOCK_MONOTONIC, HRTIMER_MODE_REL);

	priv->rx_irq = platform_get_irq_optional(pdev, 0);
	if (priv->rx_irq > 0) {
		ret = devm_request_irq(&pdev->dev, priv->rx_irq,
				       bcm6856_rx_irq_handler, 0,
				       BCM6856_DRV_NAME, priv);
		if (ret) {
			dev_warn(&pdev->dev,
				 "failed to request RX IRQ %d (%d); falling back to hrtimer\n",
				 priv->rx_irq, ret);
			priv->rx_irq = 0;
		} else {
			irq_set_affinity_and_hint(priv->rx_irq, cpumask_of(0));
			dev_info(&pdev->dev,
				 "UBUS_SLV host RX Q0 IRQ %d (GIC_SPI 128) bound -> CPU 0\n",
				 priv->rx_irq);
			if (priv->fw_loaded) {
				bcm6856_be32_write(1U,
						   priv->bbh + BCM6856_BBH_RX_IRQ_ENABLE);
				wmb();
				WRITE_ONCE(priv->use_rx_irq, true);
			}
		}
	} else {
		priv->rx_irq = 0;
	}

	priv->rx_irq1 = platform_get_irq_optional(pdev, 1);
	if (priv->rx_irq1 > 0) {
		ret = devm_request_irq(&pdev->dev, priv->rx_irq1,
				       bcm6856_rx_irq1_handler, 0,
				       "bcm6856_xrdp-rss1", priv);
		if (ret) {
			dev_warn(&pdev->dev,
				 "failed to request RX RSS Q1 IRQ %d (%d)\n",
				 priv->rx_irq1, ret);
			priv->rx_irq1 = 0;
		} else {
			if (cpu_online(1))
				irq_set_affinity_and_hint(priv->rx_irq1, cpumask_of(1));
			dev_info(&pdev->dev,
				 "UBUS_SLV host RX RSS Q1 IRQ %d (GIC_SPI 129) bound -> CPU %d\n",
				 priv->rx_irq1, cpu_online(1) ? 1 : 0);
		}
	} else {
		priv->rx_irq1 = 0;
	}

	/* Register the 4 Ethernet net_devices (eth0..eth3) + PON WAN net_device (pon0) */
	ret = bcm6856_register_ports(priv);
	if (ret)
		goto err_ports;
	ret = bcm6856_register_pon_port(priv);
	if (ret)
		goto err_ports;

	/* Start 2s 64-bit hardware UNIMAC MIB / PON BBH wrap-protection worker */
	INIT_DELAYED_WORK(&priv->mib_work, bcm6856_mib_work_fn);
	schedule_delayed_work(&priv->mib_work, 2 * HZ);

	/* Debugfs (/sys/kernel/debug/xrdp/) & sysfs (/sys/kernel/bcm6856_rnr/) */
	ret = bcm6856_debug_init(priv);
	if (ret)
		dev_warn(&pdev->dev, "debugfs/sysfs init partial error: %d\n",
			 ret);

	return 0;

err_ports:
	WRITE_ONCE(priv->stopping, true);
	mutex_lock(&priv->state_lock);
	WRITE_ONCE(priv->pon_configured, false);
	WRITE_ONCE(priv->open_ports_mask, 0U);
	bcm6856_rx_engine_update_locked(priv);
	{
		unsigned long ier_flags;

		spin_lock_irqsave(&priv->ier_lock, ier_flags);
		priv->ier_mask = 0U;
		writel_relaxed(0U, priv->xrdp + BCM6856_XRDP_UBUS_SLV_IER);
		wmb();
		spin_unlock_irqrestore(&priv->ier_lock, ier_flags);
	}
	if (priv->rx_irq > 0)
		synchronize_irq(priv->rx_irq);
	if (priv->rx_irq1 > 0)
		synchronize_irq(priv->rx_irq1);
	hrtimer_cancel(&priv->rx_timer);
	mutex_unlock(&priv->state_lock);

	if (priv->rx_irq > 0) {
		irq_set_affinity_and_hint(priv->rx_irq, NULL);
		devm_free_irq(&pdev->dev, priv->rx_irq, priv);
		priv->rx_irq = 0;
	}
	if (priv->rx_irq1 > 0) {
		irq_set_affinity_and_hint(priv->rx_irq1, NULL);
		devm_free_irq(&pdev->dev, priv->rx_irq1, priv);
		priv->rx_irq1 = 0;
	}
	bcm6856_unregister_ports(priv);
	netif_napi_del(&priv->rx_napi1);
	free_netdev(priv->napi_dev1);
err_napi0:
	netif_napi_del(&priv->rx_napi);
	free_netdev(priv->napi_dev);
err_mdio:
	bcm6856_mdio5_remove(priv);
err_clear_priv:
	bcm685xx_xrdp_unregister_backend(&bcm6856_backend_ops);
	{
		unsigned long reg_flags;

		spin_lock_irqsave(&bcm6856_xrdp_reg_lock, reg_flags);
		if (g_bcm6856_xrdp_reg_priv == priv)
			g_bcm6856_xrdp_reg_priv = NULL;
		spin_unlock_irqrestore(&bcm6856_xrdp_reg_lock, reg_flags);
	}
	mutex_lock(&bcm6856_offload_lock);
	if (g_bcm6856_xrdp_priv == priv)
		g_bcm6856_xrdp_priv = NULL;
	mutex_unlock(&bcm6856_offload_lock);
	return ret;
}

static void bcm6856_xrdp_remove(struct platform_device *pdev)
{
	struct bcm6856_xrdp_priv *priv = platform_get_drvdata(pdev);
	unsigned long reg_flags, ier_flags;

	WRITE_ONCE(priv->stopping, true);
	bcm685xx_xrdp_unregister_backend(&bcm6856_backend_ops);
	bcm6856_do_unregister_pon_ops();

	spin_lock_irqsave(&bcm6856_xrdp_reg_lock, reg_flags);
	if (g_bcm6856_xrdp_reg_priv == priv)
		g_bcm6856_xrdp_reg_priv = NULL;
	spin_unlock_irqrestore(&bcm6856_xrdp_reg_lock, reg_flags);

	mutex_lock(&bcm6856_offload_lock);
	if (g_bcm6856_xrdp_priv == priv)
		g_bcm6856_xrdp_priv = NULL;
	mutex_unlock(&bcm6856_offload_lock);

	mutex_lock(&priv->state_lock);
	WRITE_ONCE(priv->pon_configured, false);
	WRITE_ONCE(priv->open_ports_mask, 0U);
	bcm6856_rx_engine_update_locked(priv);
	spin_lock_irqsave(&priv->ier_lock, ier_flags);
	priv->ier_mask = 0U;
	writel_relaxed(0U, priv->xrdp + BCM6856_XRDP_UBUS_SLV_IER);
	wmb();
	spin_unlock_irqrestore(&priv->ier_lock, ier_flags);
	if (priv->rx_irq > 0)
		synchronize_irq(priv->rx_irq);
	if (priv->rx_irq1 > 0)
		synchronize_irq(priv->rx_irq1);
	hrtimer_cancel(&priv->rx_timer);
	mutex_unlock(&priv->state_lock);

	if (priv->rx_irq > 0) {
		irq_set_affinity_and_hint(priv->rx_irq, NULL);
		devm_free_irq(&pdev->dev, priv->rx_irq, priv);
		priv->rx_irq = 0;
	}
	if (priv->rx_irq1 > 0) {
		irq_set_affinity_and_hint(priv->rx_irq1, NULL);
		devm_free_irq(&pdev->dev, priv->rx_irq1, priv);
		priv->rx_irq1 = 0;
	}

	cancel_delayed_work_sync(&priv->mib_work);
	bcm6856_debug_remove(priv);
	bcm6856_unregister_ports(priv);
	if (priv->napi_dev1) {
		netif_napi_del(&priv->rx_napi1);
		free_netdev(priv->napi_dev1);
		priv->napi_dev1 = NULL;
	}
	if (priv->napi_dev) {
		netif_napi_del(&priv->rx_napi);
		free_netdev(priv->napi_dev);
		priv->napi_dev = NULL;
	}
	bcm6856_mdio5_remove(priv);
}

static const struct of_device_id bcm6856_xrdp_of_match[] = {
	{ .compatible = "brcm,bcm6856-xrdp-enet" },
	{ .compatible = "brcm,bcm6856-xrdp" },
	{ .compatible = "tianyi,tewa-1108v-xrdp" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, bcm6856_xrdp_of_match);

static struct platform_driver bcm6856_xrdp_driver = {
	.probe	= bcm6856_xrdp_probe,
	.remove	= bcm6856_xrdp_remove,
	.driver	= {
		.name			= BCM6856_DRV_NAME,
		.of_match_table		= bcm6856_xrdp_of_match,
		.suppress_bind_attrs	= true,
	},
};

static int __init bcm6856_xrdp_mod_init(void)
{
	int ret;

	ret = bcm6856_yt8821_register_fixup();
	if (ret)
		pr_warn(BCM6856_DRV_NAME
			": YT8821C fixup register failed: %d\n", ret);

	ret = platform_driver_register(&bcm6856_xrdp_driver);
	if (ret) {
		bcm6856_yt8821_unregister_fixup();
		return ret;
	}
	return 0;
}

static void __exit bcm6856_xrdp_mod_exit(void)
{
	platform_driver_unregister(&bcm6856_xrdp_driver);
	bcm6856_yt8821_unregister_fixup();
}

module_init(bcm6856_xrdp_mod_init);
module_exit(bcm6856_xrdp_mod_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Broadcom BCM685xx OpenWrt Contributors");
MODULE_DESCRIPTION("Broadcom BCM685xx XRDP Multi-Port Ethernet & MDIO5 Driver");
MODULE_VERSION(BCM6856_DRV_VERSION);
MODULE_FIRMWARE(BCM6856_RNR_FW_NAME);
MODULE_FIRMWARE(BCM6856_RNR_FW_FASTPATH);
