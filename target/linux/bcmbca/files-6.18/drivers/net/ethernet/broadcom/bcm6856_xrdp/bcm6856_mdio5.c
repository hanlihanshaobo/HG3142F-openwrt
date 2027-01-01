// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Broadcom BCM6856 MDIO5 controller driver (Clause 22 + Clause 45).
 *
 * Exposes a single Linux mii_bus backed by MDIO5 (0xff802060 / 0xff802064) and
 * MdioMasterSelect (0xff85a068):
 *   master 0: internal EGPHY (addrs 1..3) and SGMIIPLUS2 SerDes (addr 6)
 *   master 1: external Motorcomm YT8821C 2.5G PHY (addr 7, configurable via
 *             DT property "brcm,external-phy-mask").
 *
 * Lock ordering: mii_bus->mdio_lock (outer) -> mdio->lock (inner).
 * Internal callers (SGMIIPLUS2 / QEGPHY RDB) call bcm6856_mdio5_*() directly
 * without acquiring mii_bus->mdio_lock, keeping all hardware access atomic.
 */

#include <linux/errno.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/of.h>
#include <linux/of_mdio.h>
#include <linux/phy.h>
#include <linux/platform_device.h>

#include "bcm6856_xrdp.h"

#define MDIO5_POLL_SLEEP_US	10
#define MDIO5_POLL_TIMEOUT_US	20000

static void bcm6856_mdio5_configure(struct bcm6856_mdio5 *mdio, int phy,
				    bool c22, int master_override)
{
	u32 master;
	u32 cfg;

	if (master_override >= 0)
		master = master_override ? 1U : 0U;
	else
		master = (mdio->ext_phy_mask & BIT(phy & 0x1f)) ? 1U : 0U;

	if (mdio->cur_master != master) {
		writel_relaxed(master, mdio->aux);
		/* Ensure mux write reaches peripheral bus before MDIO_CMD. */
		(void)readl_relaxed(mdio->aux);
		mdio->cur_master = master;
	}

	cfg = readl_relaxed(mdio->base + BCM6856_MDIO_CFG);
	cfg &= BCM6856_MDIO_CFG_KEEP_MASK;
	cfg |= BCM6856_MDIO_CFG_CLK_SET;
	if (c22)
		cfg |= BCM6856_MDIO_CFG_C22;
	writel_relaxed(cfg, mdio->base + BCM6856_MDIO_CFG);
}

static int bcm6856_mdio5_wait(struct bcm6856_mdio5 *mdio, bool check_read_fail)
{
	u32 v;
	int ret;

	ret = readl_poll_timeout(mdio->base + BCM6856_MDIO_CMD, v,
				 !(v & BCM6856_MDIO_CMD_START_BUSY),
				 MDIO5_POLL_SLEEP_US, MDIO5_POLL_TIMEOUT_US);
	if (ret)
		return ret;
	if (check_read_fail && (v & BCM6856_MDIO_CMD_READ_FAIL)) {
		writel_relaxed(0, mdio->base + BCM6856_MDIO_CMD);
		return -ENODEV;
	}
	return 0;
}

static u32 bcm6856_mdio5_cmd(u32 op, int phy, int dev_or_reg, u16 data)
{
	return BCM6856_MDIO_CMD_START_BUSY |
	       (op << BCM6856_MDIO_CMD_OP_SHIFT) |
	       (((u32)phy & 0x1fU) << BCM6856_MDIO_CMD_PMD_SHIFT) |
	       (((u32)dev_or_reg & 0x1fU) << BCM6856_MDIO_CMD_REG_SHIFT) |
	       (u32)data;
}

static int __bcm6856_mdio5_read_c22(struct bcm6856_mdio5 *mdio, int phy,
				    int reg, int master_override)
{
	int ret;

	if (phy < 0 || phy >= PHY_MAX_ADDR || reg < 0 || reg > 0x1f)
		return -EINVAL;

	mutex_lock(&mdio->lock);
	bcm6856_mdio5_configure(mdio, phy, true, master_override);
	writel_relaxed(bcm6856_mdio5_cmd(BCM6856_MDIO_OP_RD_C22, phy, reg, 0),
		       mdio->base + BCM6856_MDIO_CMD);
	ret = bcm6856_mdio5_wait(mdio, true);
	if (ret == -ENODEV)
		ret = 0xffff;
	else if (!ret)
		ret = readl_relaxed(mdio->base + BCM6856_MDIO_CMD) & 0xffff;
	mutex_unlock(&mdio->lock);

	return ret;
}

static int __bcm6856_mdio5_write_c22(struct bcm6856_mdio5 *mdio, int phy,
				     int reg, u16 val, int master_override)
{
	int ret;

	if (phy < 0 || phy >= PHY_MAX_ADDR || reg < 0 || reg > 0x1f)
		return -EINVAL;

	mutex_lock(&mdio->lock);
	bcm6856_mdio5_configure(mdio, phy, true, master_override);
	writel_relaxed(bcm6856_mdio5_cmd(BCM6856_MDIO_OP_WR, phy, reg, val),
		       mdio->base + BCM6856_MDIO_CMD);
	ret = bcm6856_mdio5_wait(mdio, false);
	mutex_unlock(&mdio->lock);

	return ret;
}

static int __bcm6856_mdio5_read_c45(struct bcm6856_mdio5 *mdio, int phy,
				    int devad, int reg, int master_override)
{
	int ret;

	if (phy < 0 || phy >= PHY_MAX_ADDR || devad < 0 || devad > 0x1f ||
	    reg < 0 || reg > 0xffff)
		return -EINVAL;

	mutex_lock(&mdio->lock);
	bcm6856_mdio5_configure(mdio, phy, false, master_override);

	/* Step 1: Clause 45 address cycle */
	writel_relaxed(bcm6856_mdio5_cmd(BCM6856_MDIO_OP_C45_ADDR, phy, devad,
					 (u16)reg),
		       mdio->base + BCM6856_MDIO_CMD);
	ret = bcm6856_mdio5_wait(mdio, false);
	if (ret)
		goto out;

	/* Step 2: Clause 45 read cycle */
	writel_relaxed(bcm6856_mdio5_cmd(BCM6856_MDIO_OP_RD_C45, phy, devad, 0),
		       mdio->base + BCM6856_MDIO_CMD);
	ret = bcm6856_mdio5_wait(mdio, true);
	if (ret == -ENODEV)
		ret = 0xffff;
	else if (!ret)
		ret = readl_relaxed(mdio->base + BCM6856_MDIO_CMD) & 0xffff;

out:
	mutex_unlock(&mdio->lock);
	return ret;
}

static int __bcm6856_mdio5_write_c45(struct bcm6856_mdio5 *mdio, int phy,
				     int devad, int reg, u16 val,
				     int master_override)
{
	int ret;

	if (phy < 0 || phy >= PHY_MAX_ADDR || devad < 0 || devad > 0x1f ||
	    reg < 0 || reg > 0xffff)
		return -EINVAL;

	mutex_lock(&mdio->lock);
	bcm6856_mdio5_configure(mdio, phy, false, master_override);

	/* Step 1: Clause 45 address cycle */
	writel_relaxed(bcm6856_mdio5_cmd(BCM6856_MDIO_OP_C45_ADDR, phy, devad,
					 (u16)reg),
		       mdio->base + BCM6856_MDIO_CMD);
	ret = bcm6856_mdio5_wait(mdio, false);
	if (ret)
		goto out;

	/* Step 2: Clause 45 write cycle */
	writel_relaxed(bcm6856_mdio5_cmd(BCM6856_MDIO_OP_WR, phy, devad, val),
		       mdio->base + BCM6856_MDIO_CMD);
	ret = bcm6856_mdio5_wait(mdio, false);

out:
	mutex_unlock(&mdio->lock);
	return ret;
}

int bcm6856_mdio5_read_c22(struct bcm6856_mdio5 *mdio, int phy, int reg)
{
	return __bcm6856_mdio5_read_c22(mdio, phy, reg, -1);
}

int bcm6856_mdio5_write_c22(struct bcm6856_mdio5 *mdio, int phy, int reg,
			    u16 val)
{
	return __bcm6856_mdio5_write_c22(mdio, phy, reg, val, -1);
}

int bcm6856_mdio5_read_c45(struct bcm6856_mdio5 *mdio, int phy, int devad,
			   int reg)
{
	return __bcm6856_mdio5_read_c45(mdio, phy, devad, reg, -1);
}

int bcm6856_mdio5_write_c45(struct bcm6856_mdio5 *mdio, int phy, int devad,
			    int reg, u16 val)
{
	return __bcm6856_mdio5_write_c45(mdio, phy, devad, reg, val, -1);
}

static inline int bcm6856_mii_bus_master(struct mii_bus *bus)
{
	struct bcm6856_mdio5 *mdio = bus->priv;

	if (mdio->ext_mii_bus)
		return (bus == mdio->ext_mii_bus) ? 1 : 0;
	return -1;
}

static int bcm6856_mii_read(struct mii_bus *bus, int addr, int regnum)
{
	return __bcm6856_mdio5_read_c22(bus->priv, addr, regnum,
					bcm6856_mii_bus_master(bus));
}

static int bcm6856_mii_write(struct mii_bus *bus, int addr, int regnum, u16 val)
{
	return __bcm6856_mdio5_write_c22(bus->priv, addr, regnum, val,
					 bcm6856_mii_bus_master(bus));
}

static int bcm6856_mii_read_c45(struct mii_bus *bus, int addr, int devnum,
				int regnum)
{
	return __bcm6856_mdio5_read_c45(bus->priv, addr, devnum, regnum,
					bcm6856_mii_bus_master(bus));
}

static int bcm6856_mii_write_c45(struct mii_bus *bus, int addr, int devnum,
				 int regnum, u16 val)
{
	return __bcm6856_mdio5_write_c45(bus->priv, addr, devnum, regnum, val,
					 bcm6856_mii_bus_master(bus));
}

/*
 * Single-DTS multi-variant 2.5G PHY fallback:
 * TEWA-1108V ships with either Motorcomm YT8821C (Clause 22) or Realtek
 * RTL8221B (Clause 22/45) on MDIO addr 7 / GPIO 23.  When the DT node omits
 * "ethernet-phy-ieee802.3-c45", of_mdiobus_register() probes Clause 22 first;
 * if no C22 PHY answered (e.g. C45-only strapped RTL8221B), retry with native
 * Clause 45 and bind it to the exact same DT child node.
 */
static int bcm6856_mdio5_probe_c45_fallback(struct bcm6856_xrdp_priv *priv,
					    struct mii_bus *bus,
					    struct device_node *np)
{
	struct device_node *child;

	if (!np)
		return 0;

	for_each_available_child_of_node(np, child) {
		struct phy_device *phy;
		int addr, ret;

		if (!of_mdiobus_child_is_phy(child) ||
		    of_device_is_compatible(child, "ethernet-phy-ieee802.3-c45"))
			continue;

		addr = of_mdio_parse_addr(&bus->dev, child);
		if (addr < 0 || addr >= PHY_MAX_ADDR ||
		    addr == BCM6856_SGMII_MDIO_ADDR)
			continue;

		if (mdiobus_get_phy(bus, addr))
			continue;

		phy = get_phy_device(bus, addr, true);
		if (IS_ERR(phy)) {
			ret = PTR_ERR(phy);
			if (ret == -EPROBE_DEFER) {
				of_node_put(child);
				return -EPROBE_DEFER;
			}
			continue;
		}

		ret = of_mdiobus_phy_device_register(bus, phy, child, addr);
		if (ret) {
			phy_device_free(phy);
			if (ret == -EPROBE_DEFER) {
				of_node_put(child);
				return -EPROBE_DEFER;
			}
			dev_warn(priv->dev,
				 "MDIO5 addr %d: C45 PHY register failed: %d\n",
				 addr, ret);
			continue;
		}

		dev_info(priv->dev,
			 "MDIO5 addr %d: auto-probed Clause 45 PHY (PMA ID 0x%08x)\n",
			 addr, phy->c45_ids.device_ids[MDIO_MMD_PMAPMD]);
	}

	return 0;
}

static struct mii_bus *bcm6856_mdio5_alloc_bus(struct bcm6856_xrdp_priv *priv,
					       const char *suffix,
					       struct device_node *np,
					       bool is_ext, int *err_out)
{
	struct bcm6856_mdio5 *mdio = &priv->mdio;
	struct mii_bus *bus;
	int ret;

	bus = devm_mdiobus_alloc(priv->dev);
	if (!bus) {
		*err_out = -ENOMEM;
		return NULL;
	}

	bus->name = "bcm6856-mdio5";
	snprintf(bus->id, MII_BUS_ID_SIZE, "%s-%s", dev_name(priv->dev), suffix);
	bus->parent = priv->dev;
	bus->priv = mdio;
	bus->read = bcm6856_mii_read;
	bus->write = bcm6856_mii_write;
	bus->read_c45 = bcm6856_mii_read_c45;
	bus->write_c45 = bcm6856_mii_write_c45;

	/* Reserve addr 6 (internal SGMIIPLUS2 SerDes) if auto-scanned */
	bus->phy_mask = BIT(BCM6856_SGMII_MDIO_ADDR);

	/*
	 * Publish ext_mii_bus BEFORE of_mdiobus_register() so bcm6856_mii_bus_master()
	 * routes mdio-ext probes onto Master 1 from the very first MDIO transaction.
	 */
	if (is_ext)
		mdio->ext_mii_bus = bus;
	else
		mdio->mii_bus = bus;

	ret = of_mdiobus_register(bus, np);
	if (ret) {
		if (is_ext)
			mdio->ext_mii_bus = NULL;
		else
			mdio->mii_bus = NULL;
		dev_err_probe(priv->dev, ret,
			      "failed to register MDIO5 bus (%s)\n", suffix);
		*err_out = ret;
		return NULL;
	}

	ret = bcm6856_mdio5_probe_c45_fallback(priv, bus, np);
	if (ret) {
		mdiobus_unregister(bus);
		if (is_ext)
			mdio->ext_mii_bus = NULL;
		else
			mdio->mii_bus = NULL;
		*err_out = ret;
		return NULL;
	}

	*err_out = 0;
	return bus;
}

int bcm6856_mdio5_init(struct bcm6856_xrdp_priv *priv,
		       struct device_node *mdio_np,
		       struct device_node *mdio_int_np,
		       struct device_node *mdio_ext_np)
{
	struct bcm6856_mdio5 *mdio = &priv->mdio;
	int ret;

	mdio->parent = priv;
	mutex_init(&mdio->lock);
	mdio->cur_master = ~0U;
	/* Live TEWA-1108V silicon verified: master 0 serves EGPHY 1..3, SGMII 6, AND YT8821C 7. */
	mdio->ext_phy_mask = 0;

	if (mdio_np)
		of_property_read_u32(mdio_np, "brcm,external-phy-mask",
				     &mdio->ext_phy_mask);

	if (!mdio->base) {
		mdio->base = devm_ioremap(priv->dev, BCM6856_PHYS_MDIO5,
					  BCM6856_SIZE_MDIO5);
		if (!mdio->base)
			return -ENOMEM;
	}
	if (!mdio->aux) {
		mdio->aux = devm_ioremap(priv->dev, BCM6856_PHYS_MDIO5_AUX,
					 BCM6856_SIZE_MDIO5_AUX);
		if (!mdio->aux)
			return -ENOMEM;
	}

	/* Force initial master=0 & C22 clock config before any PHY access */
	mutex_lock(&mdio->lock);
	bcm6856_mdio5_configure(mdio, 1, true, 0);
	mutex_unlock(&mdio->lock);

	if (mdio_np || (!mdio_int_np && !mdio_ext_np)) {
		if (!bcm6856_mdio5_alloc_bus(priv, "mdio5", mdio_np, false, &ret))
			return ret;
	} else {
		/* Dual-bus DT layout (mdio-int master=0, mdio-ext master=1) */
		if (mdio_int_np) {
			if (!bcm6856_mdio5_alloc_bus(priv, "mdio-int",
						     mdio_int_np, false, &ret))
				return ret;
		}
		if (mdio_ext_np) {
			if (!bcm6856_mdio5_alloc_bus(priv, "mdio-ext",
						     mdio_ext_np, true, &ret)) {
				if (mdio->mii_bus) {
					mdiobus_unregister(mdio->mii_bus);
					mdio->mii_bus = NULL;
				}
				return ret;
			}
		}
	}

	dev_info(priv->dev,
		 "MDIO5 ready (C22+C45, ext_phy_mask=0x%08x, dual_bus=%d)\n",
		 mdio->ext_phy_mask, mdio->ext_mii_bus ? 1 : 0);
	return 0;
}

void bcm6856_mdio5_remove(struct bcm6856_xrdp_priv *priv)
{
	if (priv->mdio.ext_mii_bus) {
		mdiobus_unregister(priv->mdio.ext_mii_bus);
		priv->mdio.ext_mii_bus = NULL;
	}
	if (priv->mdio.mii_bus) {
		mdiobus_unregister(priv->mdio.mii_bus);
		priv->mdio.mii_bus = NULL;
	}
}
