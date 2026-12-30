// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Broadcom BCM68580 Rev B0 LPORT_MDIO (0x8013d400) Clause 22/45 controller
 * and clean-room BCM84891L B0 (3590:5081) C45 firmware loader & link manager.
 *
 * Pure open-source GPL-2.0-or-later implementation (ZERO embedded blobs).
 *   - eth0..eth2 (internal QEGPHY, C22 MDIO 1..3) work 100% zero-blob.
 *   - eth3 (external BCM84891L B0, C45 MDIO 0x1e) checks whether firmware is
 *     already running with valid CRC, otherwise loads user-extracted
 *     "brcm/bcm84891l_b0.bin" via standard Linux request_firmware() and
 *     degrades gracefully if absent.
 */

#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/firmware.h>
#include <linux/hwmon.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/jiffies.h>
#include <linux/mdio.h>
#include <linux/of.h>
#include <linux/of_mdio.h>
#include <linux/phy.h>
#include <linux/unaligned.h>

#include "bcm6858_xrdp.h"

#define LPORT_MDIO_POLL_SLEEP_US	10
#define LPORT_MDIO_POLL_TIMEOUT_US	20000

/* BCM84891L B0 Clause 45 MMD registers */
#define BCM84891L_PMA_CTRL		0x0000U
#define BCM84891L_PMA_ID1		0x0002U
#define BCM84891L_PMA_ID2		0x0003U
#define BCM84891L_PMA_RUNNING_VAL	0x2040U
#define BCM84891L_PMA_RESET		0x8000U

/* Blackfin ARM on-chip RAM loader indirect registers (MMD 1) */
#define BCM84891L_DL_CTRL		0xa817U
#define BCM84891L_DL_ADDR_LO		0xa819U
#define BCM84891L_DL_ADDR_HI		0xa81aU
#define BCM84891L_DL_DATA_LO		0xa81bU
#define BCM84891L_DL_DATA_HI		0xa81cU
#define BCM84891L_DL_MISC		0xa010U

/* Autoneg / MDIX / Wirespeed registers (MMD 7) */
#define BCM84891L_AN_COPPER_MISC	0x902fU
#define BCM84891L_AN_FORCE_AUTO_MDIX	BIT(9)
#define BCM84891L_AN_WIRESPEED_EN	BIT(4)
#define BCM84891L_AN_AUX_STATUS		0xfff9U

/* Firmware mailbox & status registers (MMD 30 / 0x1e) */
#define BCM84891L_MBOX_CMD		0x4005U
#define BCM84891L_FW_STATUS		0x400dU
#define BCM84891L_FW_CRC_MASK		0xc000U
#define BCM84891L_FW_CRC_OK		0x4000U
#define BCM84891L_FW_LINK_UP		BIT(5)
#define BCM84891L_FW_SPEED_SHIFT	2
#define BCM84891L_FW_SPEED_MASK		0x7U
#define BCM84891L_SUPER_I_STAT		0x400eU
#define BCM84891L_SUPER_I_STAT_BIT	BIT(1)
#define BCM84891L_FW_VER		0x400fU
#define BCM84891L_SUPER_I_CTRL		0x401cU
#define BCM84891L_SUPER_I_CTRL_BIT	BIT(8)
#define BCM84891L_MBOX_STAT		0x4037U
#define BCM84891L_MBOX_DATA1		0x4038U
#define BCM84891L_MBOX_DATA2		0x4039U
#define BCM84891L_MBOX_DATA3		0x403aU
#define BCM84891L_MBOX_DATA4		0x403bU
#define BCM84891L_MBOX_DATA5		0x403cU
#define BCM84891L_VEND_4110		0x4110U
#define BCM84891L_VEND_4111		0x4111U
#define BCM84891L_VEND_4113		0x4113U
#define BCM84891L_VEND_4188		0x4188U
#define BCM84891L_VEND_418C		0x418cU
#define BCM84891L_VEND_80A6		0x80a6U

/* Mailbox status codes */
#define BCM84891L_MBOX_BUSY_2		0x0002U
#define BCM84891L_MBOX_BUSY_BBBB	0xbbbbU
#define BCM84891L_MBOX_DONE_OK		0x0004U
#define BCM84891L_MBOX_DONE_ERR		0x0008U

/* PMD LED control register (MMD 1) */
#define BCM84891L_PMD_LED_CTRL		0xa83bU

/* Mailbox opcodes */
#define BCM84891L_CMD_PAIR_SWAP		0x8001U
#define BCM84891L_CMD_XFI_CFG		0x8017U
#define BCM84891L_CMD_SET_LED_MODE	0x8022U
#define BCM84891L_CMD_MISC_802E		0x802eU
#define BCM84891L_CMD_GET_VOLTAGE	0x802fU
#define BCM84891L_CMD_GET_SNR		0x8030U
#define BCM84891L_CMD_GET_CURRENT_TEMP	0x8031U

/* ------------------------------------------------------------------
 * LPORT_MDIO (0x8013d400) low-level Clause 22 & Clause 45 access
 * ------------------------------------------------------------------ */

static void bcm6858_mdio_configure(struct bcm6858_mdio *mdio, bool c22)
{
	u32 cfg;

	cfg = readl_relaxed(mdio->base + BCM6858_MDIO_CFG);
	cfg &= ~(GENMASK(11, 4) | BCM6858_MDIO_CFG_C22);
	/* Stock lport_mdio_bus_init sets BIT(13) FREE_RUN_CLK_ENABLE for external MDIO */
	cfg |= BIT(13) | (BCM6858_MDIO_CFG_CLK_DIV_VAL << BCM6858_MDIO_CFG_CLK_DIV_SH);
	if (c22)
		cfg |= BCM6858_MDIO_CFG_C22;
	writel_relaxed(cfg, mdio->base + BCM6858_MDIO_CFG);
}

static int bcm6858_mdio_wait(struct bcm6858_mdio *mdio, bool check_fail)
{
	u32 v;
	int ret;

	ret = readl_poll_timeout(mdio->base + BCM6858_MDIO_CMD, v,
				 !(v & BCM6858_MDIO_CMD_START_BUSY),
				 LPORT_MDIO_POLL_SLEEP_US,
				 LPORT_MDIO_POLL_TIMEOUT_US);
	if (ret)
		return ret;
	if (check_fail && (v & BCM6858_MDIO_CMD_FAIL)) {
		writel_relaxed(0U, mdio->base + BCM6858_MDIO_CMD);
		return -ENODEV;
	}
	return 0;
}

static u32 bcm6858_mdio_cmd(u32 op, int phy, int dev_or_reg, u16 data)
{
	return BCM6858_MDIO_CMD_START_BUSY |
	       (op << BCM6858_MDIO_CMD_OP_SHIFT) |
	       (((u32)phy & 0x1fU) << BCM6858_MDIO_CMD_PHY_SHIFT) |
	       (((u32)dev_or_reg & 0x1fU) << BCM6858_MDIO_CMD_REG_SHIFT) |
	       (u32)data;
}

int bcm6858_mdio_read_c22(struct bcm6858_mdio *mdio, int phy, int reg)
{
	int ret;

	if (phy < 0 || phy >= PHY_MAX_ADDR || reg < 0 || reg > 0x1f)
		return -EINVAL;

	mutex_lock(&mdio->lock);
	bcm6858_mdio_configure(mdio, true);
	writel_relaxed(bcm6858_mdio_cmd(BCM6858_MDIO_OP_RD_C22, phy, reg, 0),
		       mdio->base + BCM6858_MDIO_CMD);
	ret = bcm6858_mdio_wait(mdio, true);
	if (ret == -ENODEV)
		ret = 0xffff;
	else if (!ret)
		ret = readl_relaxed(mdio->base + BCM6858_MDIO_CMD) & 0xffff;
	mutex_unlock(&mdio->lock);
	return ret;
}

int bcm6858_mdio_write_c22(struct bcm6858_mdio *mdio, int phy, int reg, u16 val)
{
	int ret;

	if (phy < 0 || phy >= PHY_MAX_ADDR || reg < 0 || reg > 0x1f)
		return -EINVAL;

	mutex_lock(&mdio->lock);
	bcm6858_mdio_configure(mdio, true);
	writel_relaxed(bcm6858_mdio_cmd(BCM6858_MDIO_OP_WR, phy, reg, val),
		       mdio->base + BCM6858_MDIO_CMD);
	ret = bcm6858_mdio_wait(mdio, false);
	mutex_unlock(&mdio->lock);
	return ret;
}

int bcm6858_mdio_read_c45(struct bcm6858_mdio *mdio, int phy, int devad, int reg)
{
	int ret;

	if (phy < 0 || phy >= PHY_MAX_ADDR || devad < 0 || devad > 0x1f ||
	    reg < 0 || reg > 0xffff)
		return -EINVAL;

	mutex_lock(&mdio->lock);
	bcm6858_mdio_configure(mdio, false);

	writel_relaxed(bcm6858_mdio_cmd(BCM6858_MDIO_OP_C45_ADDR, phy, devad,
					(u16)reg),
		       mdio->base + BCM6858_MDIO_CMD);
	ret = bcm6858_mdio_wait(mdio, false);
	if (ret)
		goto out;

	writel_relaxed(bcm6858_mdio_cmd(BCM6858_MDIO_OP_RD_C45, phy, devad, 0),
		       mdio->base + BCM6858_MDIO_CMD);
	ret = bcm6858_mdio_wait(mdio, true);
	if (ret == -ENODEV)
		ret = 0xffff;
	else if (!ret)
		ret = readl_relaxed(mdio->base + BCM6858_MDIO_CMD) & 0xffff;

out:
	mutex_unlock(&mdio->lock);
	return ret;
}

int bcm6858_mdio_write_c45(struct bcm6858_mdio *mdio, int phy, int devad,
			   int reg, u16 val)
{
	int ret;

	if (phy < 0 || phy >= PHY_MAX_ADDR || devad < 0 || devad > 0x1f ||
	    reg < 0 || reg > 0xffff)
		return -EINVAL;

	mutex_lock(&mdio->lock);
	bcm6858_mdio_configure(mdio, false);

	writel_relaxed(bcm6858_mdio_cmd(BCM6858_MDIO_OP_C45_ADDR, phy, devad,
					(u16)reg),
		       mdio->base + BCM6858_MDIO_CMD);
	ret = bcm6858_mdio_wait(mdio, false);
	if (ret)
		goto out;

	writel_relaxed(bcm6858_mdio_cmd(BCM6858_MDIO_OP_WR, phy, devad, val),
		       mdio->base + BCM6858_MDIO_CMD);
	ret = bcm6858_mdio_wait(mdio, false);

out:
	mutex_unlock(&mdio->lock);
	return ret;
}

static int bcm6858_mii_read_c22(struct mii_bus *bus, int phy, int reg)
{
	return bcm6858_mdio_read_c22(bus->priv, phy, reg);
}

static int bcm6858_mii_write_c22(struct mii_bus *bus, int phy, int reg, u16 val)
{
	return bcm6858_mdio_write_c22(bus->priv, phy, reg, val);
}

static int bcm6858_mii_read_c45(struct mii_bus *bus, int phy, int devad, int reg)
{
	return bcm6858_mdio_read_c45(bus->priv, phy, devad, reg);
}

static int bcm6858_mii_write_c45(struct mii_bus *bus, int phy, int devad,
				 int reg, u16 val)
{
	return bcm6858_mdio_write_c45(bus->priv, phy, devad, reg, val);
}

int bcm6858_mdio_init(struct bcm6858_xrdp_priv *priv,
		      struct device_node *mdio_np)
{
	struct bcm6858_mdio *mdio = &priv->mdio;
	struct mii_bus *bus;
	int ret;

	mdio->parent = priv;
	mdio->base = priv->lport + BCM6858_LPORT_MDIO;
	mutex_init(&mdio->lock);
	mutex_init(&priv->xgphy.mbox_lock);

	/* Initialize MDIO clock divider (0x0c) */
	bcm6858_mdio_configure(mdio, true);

	bus = mdiobus_alloc();
	if (!bus)
		return -ENOMEM;

	bus->name = "bcm6858-lport-mdio";
	snprintf(bus->id, MII_BUS_ID_SIZE, "%s", dev_name(priv->dev));
	bus->parent = priv->dev;
	bus->priv = mdio;
	bus->read = bcm6858_mii_read_c22;
	bus->write = bcm6858_mii_write_c22;
	bus->read_c45 = bcm6858_mii_read_c45;
	bus->write_c45 = bcm6858_mii_write_c45;
	/* Only auto-scan QEGPHY addresses 1..3; BCM84891L (0x1e) is managed directly */
	bus->phy_mask = ~(u32)(BIT(1) | BIT(2) | BIT(3));

	if (mdio_np)
		ret = of_mdiobus_register(bus, mdio_np);
	else
		ret = mdiobus_register(bus);

	if (ret) {
		mdiobus_free(bus);
		return ret;
	}

	mdio->mii_bus = bus;
	return 0;
}

void bcm6858_mdio_remove(struct bcm6858_xrdp_priv *priv)
{
#if IS_REACHABLE(CONFIG_HWMON)
	if (priv->xgphy.hwmon_dev) {
		hwmon_device_unregister(priv->xgphy.hwmon_dev);
		priv->xgphy.hwmon_dev = NULL;
	}
#endif
	if (priv->mdio.mii_bus) {
		mdiobus_unregister(priv->mdio.mii_bus);
		mdiobus_free(priv->mdio.mii_bus);
		priv->mdio.mii_bus = NULL;
	}
}

/* ------------------------------------------------------------------
 * Clean-room BCM84891L B0 (3590:5081) C45 firmware loader & mailbox
 * ------------------------------------------------------------------ */

static int bcm84891l_rd(struct bcm6858_xrdp_priv *priv, u8 devad, u16 reg)
{
	return bcm6858_mdio_read_c45(&priv->mdio, priv->xgphy.addr, devad, reg);
}

static int bcm84891l_wr(struct bcm6858_xrdp_priv *priv, u8 devad, u16 reg,
			u16 val)
{
	return bcm6858_mdio_write_c45(&priv->mdio, priv->xgphy.addr, devad, reg,
				      val);
}

static bool bcm84891l_fw_is_running(struct bcm6858_xrdp_priv *priv)
{
	int pma, st;

	pma = bcm84891l_rd(priv, MDIO_MMD_PMAPMD, BCM84891L_PMA_CTRL);
	if (pma < 0 || pma != BCM84891L_PMA_RUNNING_VAL)
		return false;

	st = bcm84891l_rd(priv, MDIO_MMD_VEND1, BCM84891L_FW_STATUS);
	if (st < 0)
		return false;

	return (st & BCM84891L_FW_CRC_MASK) == BCM84891L_FW_CRC_OK;
}

static int bcm84891l_wait_running(struct bcm6858_xrdp_priv *priv)
{
	int i, pma, st;

	for (i = 0; i < 1000; i++) {
		if ((i & 0x7f) == 0)
			bcm6858_wdt_gpio_kick();
		pma = bcm84891l_rd(priv, MDIO_MMD_PMAPMD, BCM84891L_PMA_CTRL);
		if (pma == BCM84891L_PMA_RUNNING_VAL)
			break;
		usleep_range(1000, 1500);
	}
	if (i == 1000)
		return -ETIMEDOUT;

	for (i = 0; i < 1000; i++) {
		if ((i & 0x7f) == 0)
			bcm6858_wdt_gpio_kick();
		st = bcm84891l_rd(priv, MDIO_MMD_VEND1, BCM84891L_FW_STATUS);
		if (st >= 0 &&
		    (st & BCM84891L_FW_CRC_MASK) == BCM84891L_FW_CRC_OK)
			return 0;
		usleep_range(1000, 1500);
	}
	return -EIO;
}

static int bcm84891l_load_firmware(struct bcm6858_xrdp_priv *priv)
{
	const struct firmware *fw = NULL;
	size_t i;
	int ret;

	ret = request_firmware_direct(&fw, BCM6858_BCM84891L_FW_NAME, priv->dev);
	if (ret) {
		dev_info(priv->dev,
			 "BCM84891L firmware '%s' unavailable (%d); eth3 10G offline (eth0..eth2 1G active zero-blob)\n",
			 BCM6858_BCM84891L_FW_NAME, ret);
		return ret;
	}

	if (!fw->size || (fw->size & 3U)) {
		dev_err(priv->dev, "BCM84891L invalid firmware size %zu\n",
			fw->size);
		release_firmware(fw);
		return -EINVAL;
	}

	dev_info(priv->dev, "uploading BCM84891L firmware '%s' (%zu bytes)...\n",
		 BCM6858_BCM84891L_FW_NAME, fw->size);

	/* Step 1: Halt BCM84891L ARM CPU (exact CFE & stock load_blackfin order) */
	ret = bcm84891l_wr(priv, MDIO_MMD_VEND1, BCM84891L_VEND_4110, 0x0001U);
	ret |= bcm84891l_wr(priv, MDIO_MMD_VEND1, BCM84891L_VEND_418C, 0x0000U);
	ret |= bcm84891l_wr(priv, MDIO_MMD_VEND1, BCM84891L_VEND_4188, 0x48f0U);
	ret |= bcm84891l_wr(priv, MDIO_MMD_PMAPMD, BCM84891L_DL_ADDR_HI, 0xf000U);
	ret |= bcm84891l_wr(priv, MDIO_MMD_PMAPMD, BCM84891L_DL_ADDR_LO, 0x3000U);
	ret |= bcm84891l_wr(priv, MDIO_MMD_PMAPMD, BCM84891L_DL_DATA_HI, 0x0000U);
	ret |= bcm84891l_wr(priv, MDIO_MMD_PMAPMD, BCM84891L_DL_DATA_LO, 0x0121U);
	ret |= bcm84891l_wr(priv, MDIO_MMD_PMAPMD, BCM84891L_DL_CTRL, 0x0009U);
	ret |= bcm84891l_wr(priv, MDIO_MMD_VEND1, BCM84891L_VEND_80A6, 0x0000U);
	ret |= bcm84891l_wr(priv, MDIO_MMD_PMAPMD, BCM84891L_DL_MISC, 0x0000U);
	ret |= bcm84891l_wr(priv, MDIO_MMD_PMAPMD, BCM84891L_PMA_CTRL,
			    BCM84891L_PMA_RESET);
	if (ret)
		goto out_rel;
	usleep_range(1000, 1500);
	ret = bcm84891l_wr(priv, MDIO_MMD_VEND1, BCM84891L_VEND_4110, 0x0001U);
	if (ret)
		goto out_rel;
	usleep_range(1000, 1500);

	/* Step 2: Stream 32-bit LE firmware words into on-chip RAM */
	ret = bcm84891l_wr(priv, MDIO_MMD_PMAPMD, BCM84891L_DL_ADDR_HI, 0x0000U);
	ret |= bcm84891l_wr(priv, MDIO_MMD_PMAPMD, BCM84891L_DL_ADDR_LO, 0x0000U);
	ret |= bcm84891l_wr(priv, MDIO_MMD_PMAPMD, BCM84891L_DL_CTRL, 0x0038U);
	if (ret)
		goto out_rel;

	for (i = 0; i < fw->size; i += 4U) {
		u32 word = get_unaligned_le32(fw->data + i);

		if ((i & 0xfffU) == 0)
			bcm6858_wdt_gpio_kick();
		ret = bcm84891l_wr(priv, MDIO_MMD_PMAPMD, BCM84891L_DL_DATA_HI,
				   (u16)(word >> 16));
		if (ret)
			goto out_rel;
		ret = bcm84891l_wr(priv, MDIO_MMD_PMAPMD, BCM84891L_DL_DATA_LO,
				   (u16)(word & 0xffffU));
		if (ret)
			goto out_rel;
	}

	ret = bcm84891l_wr(priv, MDIO_MMD_PMAPMD, BCM84891L_DL_CTRL, 0x0000U);
	if (ret)
		goto out_rel;

	/* Step 3: Start ARM CPU executing from on-chip RAM */
	ret = bcm84891l_wr(priv, MDIO_MMD_PMAPMD, BCM84891L_DL_ADDR_HI, 0xf000U);
	ret |= bcm84891l_wr(priv, MDIO_MMD_PMAPMD, BCM84891L_DL_ADDR_LO, 0x3000U);
	ret |= bcm84891l_wr(priv, MDIO_MMD_PMAPMD, BCM84891L_DL_DATA_HI, 0x0000U);
	ret |= bcm84891l_wr(priv, MDIO_MMD_PMAPMD, BCM84891L_DL_DATA_LO, 0x0020U);
	ret |= bcm84891l_wr(priv, MDIO_MMD_PMAPMD, BCM84891L_DL_CTRL, 0x0009U);
	if (ret)
		goto out_rel;

	/* Step 4: Verify CPU running (1.0x0000 == 0x2040) & CRC OK (30.0x400d) */
	ret = bcm84891l_wait_running(priv);
	if (ret)
		dev_err(priv->dev,
			"BCM84891L firmware start/CRC verification failed (%d)\n",
			ret);

out_rel:
	release_firmware(fw);
	return ret;
}

static int bcm84891l_mbox_cmd_locked(struct bcm6858_xrdp_priv *priv, u16 opcode,
				     bool has_d1, u16 d1, bool has_d2, u16 d2,
				     bool has_d3, u16 d3, bool has_d4, u16 d4,
				     u16 rsp[5])
{
	int i, st, ret;

	lockdep_assert_held(&priv->xgphy.mbox_lock);

	/* Wait until mailbox is idle (not 0x0002 / 0xbbbb) */
	for (i = 0; i < 1000; i++) {
		if ((i & 0x7f) == 0)
			bcm6858_wdt_gpio_kick();
		st = bcm84891l_rd(priv, MDIO_MMD_VEND1, BCM84891L_MBOX_STAT);
		if (st < 0)
			return st;
		if (st != BCM84891L_MBOX_BUSY_2 &&
		    st != BCM84891L_MBOX_BUSY_BBBB)
			break;
		usleep_range(1000, 1500);
	}
	if (i == 1000)
		return -ETIMEDOUT;

	if (has_d1) {
		ret = bcm84891l_wr(priv, MDIO_MMD_VEND1, BCM84891L_MBOX_DATA1, d1);
		if (ret)
			return ret;
	}
	if (has_d2) {
		ret = bcm84891l_wr(priv, MDIO_MMD_VEND1, BCM84891L_MBOX_DATA2, d2);
		if (ret)
			return ret;
	}
	if (has_d3) {
		ret = bcm84891l_wr(priv, MDIO_MMD_VEND1, BCM84891L_MBOX_DATA3, d3);
		if (ret)
			return ret;
	}
	if (has_d4) {
		ret = bcm84891l_wr(priv, MDIO_MMD_VEND1, BCM84891L_MBOX_DATA4, d4);
		if (ret)
			return ret;
	}

	ret = bcm84891l_wr(priv, MDIO_MMD_VEND1, BCM84891L_MBOX_CMD, opcode);
	if (ret)
		return ret;

	for (i = 0; i < 1000; i++) {
		if ((i & 0x7f) == 0)
			bcm6858_wdt_gpio_kick();
		st = bcm84891l_rd(priv, MDIO_MMD_VEND1, BCM84891L_MBOX_STAT);
		if (st < 0)
			return st;
		if (st == BCM84891L_MBOX_DONE_OK) {
			if (rsp) {
				for (i = 0; i < 5; i++) {
					int v = bcm84891l_rd(priv, MDIO_MMD_VEND1,
							     BCM84891L_MBOX_DATA1 + i);
					if (v < 0)
						return v;
					rsp[i] = (u16)v;
				}
			}
			return 0;
		}
		if (st == BCM84891L_MBOX_DONE_ERR)
			return -EIO;
		usleep_range(1000, 1500);
	}
	return -ETIMEDOUT;
}

static int bcm84891l_mbox_cmd(struct bcm6858_xrdp_priv *priv, u16 opcode,
			      bool has_d1, u16 d1, bool has_d2, u16 d2,
			      bool has_d3, u16 d3, bool has_d4, u16 d4)
{
	int ret;

	mutex_lock(&priv->xgphy.mbox_lock);
	ret = bcm84891l_mbox_cmd_locked(priv, opcode, has_d1, d1, has_d2, d2,
					has_d3, d3, has_d4, d4, NULL);
	mutex_unlock(&priv->xgphy.mbox_lock);
	return ret;
}

int bcm6858_bcm84891l_read_temp_mc(struct bcm6858_xrdp_priv *priv,
				   long *temp_mc)
{
	struct bcm6858_xgphy *xg = &priv->xgphy;
	u16 rsp[5] = {};
	s16 deg;
	int ret;

	if (!temp_mc)
		return -EINVAL;
	if (!xg->present || !xg->fw_ready || READ_ONCE(priv->stopping))
		return -ENODEV;

	mutex_lock(&xg->mbox_lock);
	if (xg->temp_valid && time_before(jiffies, xg->temp_jiffies + 2 * HZ)) {
		*temp_mc = xg->cached_temp_mc;
		mutex_unlock(&xg->mbox_lock);
		return 0;
	}

	ret = bcm84891l_mbox_cmd_locked(priv, BCM84891L_CMD_GET_CURRENT_TEMP,
					false, 0, false, 0, false, 0, false, 0,
					rsp);
	if (!ret) {
		deg = (s16)rsp[0];
		if (deg < -40 || deg > 150) {
			ret = -EIO;
		} else {
			xg->cached_temp_mc = (long)deg * 1000L;
			xg->temp_jiffies = jiffies;
			xg->temp_valid = true;
			*temp_mc = xg->cached_temp_mc;
		}
	}
	mutex_unlock(&xg->mbox_lock);
	return ret;
}

int bcm6858_bcm84891l_read_snr(struct bcm6858_xrdp_priv *priv, u16 snr_db10[4])
{
	struct bcm6858_xgphy *xg = &priv->xgphy;
	u16 rsp[5] = {};
	int ret;

	if (!snr_db10)
		return -EINVAL;
	if (!xg->present || !xg->fw_ready || !xg->link || READ_ONCE(priv->stopping))
		return -ENODEV;

	mutex_lock(&xg->mbox_lock);
	ret = bcm84891l_mbox_cmd_locked(priv, BCM84891L_CMD_GET_SNR,
					false, 0, false, 0, false, 0, false, 0,
					rsp);
	mutex_unlock(&xg->mbox_lock);
	if (ret)
		return ret;

	snr_db10[0] = rsp[1];
	snr_db10[1] = rsp[2];
	snr_db10[2] = rsp[3];
	snr_db10[3] = rsp[4];
	return 0;
}

#if IS_REACHABLE(CONFIG_HWMON)
static umode_t bcm84891l_hwmon_is_visible(const void *drvdata,
					  enum hwmon_sensor_types type,
					  u32 attr, int channel)
{
	if (type == hwmon_temp && channel == 0 &&
	    (attr == hwmon_temp_input || attr == hwmon_temp_label ||
	     attr == hwmon_temp_crit))
		return 0444;
	return 0;
}

static int bcm84891l_hwmon_read(struct device *dev,
				enum hwmon_sensor_types type,
				u32 attr, int channel, long *val)
{
	struct bcm6858_xrdp_priv *priv = dev_get_drvdata(dev);

	if (type == hwmon_temp && channel == 0) {
		if (attr == hwmon_temp_crit) {
			*val = 105000L;
			return 0;
		}
		if (attr == hwmon_temp_input)
			return bcm6858_bcm84891l_read_temp_mc(priv, val);
	}
	return -EOPNOTSUPP;
}

static int bcm84891l_hwmon_read_string(struct device *dev,
				       enum hwmon_sensor_types type,
				       u32 attr, int channel, const char **str)
{
	if (type == hwmon_temp && attr == hwmon_temp_label && channel == 0) {
		*str = "10G PHY";
		return 0;
	}
	return -EOPNOTSUPP;
}

static const struct hwmon_channel_info *const bcm84891l_hwmon_info[] = {
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT | HWMON_T_LABEL | HWMON_T_CRIT),
	NULL
};

static const struct hwmon_ops bcm84891l_hwmon_ops = {
	.is_visible = bcm84891l_hwmon_is_visible,
	.read = bcm84891l_hwmon_read,
	.read_string = bcm84891l_hwmon_read_string,
};

static const struct hwmon_chip_info bcm84891l_hwmon_chip = {
	.ops = &bcm84891l_hwmon_ops,
	.info = bcm84891l_hwmon_info,
};

static void bcm84891l_register_hwmon(struct bcm6858_xrdp_priv *priv)
{
	struct bcm6858_xgphy *xg = &priv->xgphy;
	long mc = 0;

	if (xg->hwmon_dev)
		return;

	/*
	 * Register hwmon unconditionally once Blackfin firmware is running:
	 * on cold upload (e.g. lazy firmware load in ndo_open), the PHY thermal
	 * ADC may still be settling for a few hundred ms, and devm_* must not
	 * be called outside probe().
	 */
	xg->hwmon_dev = hwmon_device_register_with_info(
		priv->dev, "bcm84891l", priv, &bcm84891l_hwmon_chip, NULL);
	if (IS_ERR(xg->hwmon_dev)) {
		dev_warn(priv->dev, "BCM84891L hwmon register failed: %ld\n",
			 PTR_ERR(xg->hwmon_dev));
		xg->hwmon_dev = NULL;
		return;
	}

	if (!bcm6858_bcm84891l_read_temp_mc(priv, &mc))
		dev_info(priv->dev,
			 "BCM84891L hwmon online: 10G PHY DieTemp %ld.%01ld C\n",
			 mc / 1000L, abs(mc % 1000L) / 100L);
	else
		dev_info(priv->dev, "BCM84891L hwmon online: 10G PHY\n");
}
#else
static void bcm84891l_register_hwmon(struct bcm6858_xrdp_priv *priv)
{
	(void)priv;
}
#endif

static int bcm84891l_clear_super_isolate(struct bcm6858_xrdp_priv *priv)
{
	int i, val, ret;

	val = bcm84891l_rd(priv, MDIO_MMD_VEND1, BCM84891L_SUPER_I_CTRL);
	if (val < 0)
		return val;

	ret = bcm84891l_wr(priv, MDIO_MMD_VEND1, BCM84891L_SUPER_I_CTRL,
			   (u16)(val & ~BCM84891L_SUPER_I_CTRL_BIT));
	if (ret)
		return ret;

	for (i = 0; i < 100; i++) {
		val = bcm84891l_rd(priv, MDIO_MMD_VEND1, BCM84891L_SUPER_I_STAT);
		if (val >= 0 && !(val & BCM84891L_SUPER_I_STAT_BIT))
			return 0;
		usleep_range(1000, 1500);
	}
	return -ETIMEDOUT;
}

int bcm6858_bcm84891l_init(struct bcm6858_xrdp_priv *priv, u8 phy_addr,
			   bool mdi_pair_swap)
{
	struct bcm6858_xgphy *xg = &priv->xgphy;
	int id1, id2, misc, ver, ret;

	xg->addr = phy_addr;
	xg->mdi_pair_swap = mdi_pair_swap;
	xg->present = false;
	xg->fw_ready = false;

	id1 = bcm84891l_rd(priv, MDIO_MMD_PMAPMD, BCM84891L_PMA_ID1);
	id2 = bcm84891l_rd(priv, MDIO_MMD_PMAPMD, BCM84891L_PMA_ID2);
	if (id1 < 0 || id2 < 0 || id1 == 0xffff || id1 == 0x0000) {
		dev_warn(priv->dev,
			 "BCM84891L not detected at MDIO C45 addr 0x%02x (id=%04x:%04x)\n",
			 phy_addr, id1 & 0xffff, id2 & 0xffff);
		return -ENODEV;
	}

	xg->id1 = (u16)id1;
	xg->id2 = (u16)id2;
	xg->present = true;

	dev_info(priv->dev, "detected 10G PHY at MDIO 0x%02x ID=%04x:%04x\n",
		 phy_addr, xg->id1, xg->id2);

	if (!bcm84891l_fw_is_running(priv)) {
		ret = bcm84891l_load_firmware(priv);
		if (ret)
			return 0; /* Graceful zero-blob degradation */
	} else {
		dev_info(priv->dev, "BCM84891L firmware already running with valid CRC\n");
	}

	/* Post-firmware PHY configuration sequence (verified from _phy_init) */
	bcm6858_wdt_gpio_kick();
	ret = bcm84891l_wr(priv, MDIO_MMD_PMAPMD, BCM84891L_PMA_CTRL,
			   BCM84891L_PMA_RESET);
	if (!ret)
		ret = bcm84891l_wait_running(priv);
	bcm6858_wdt_gpio_kick();
	if (ret) {
		dev_err(priv->dev, "BCM84891L post-reset wait failed (%d)\n", ret);
		return ret;
	}

	bcm84891l_wr(priv, MDIO_MMD_VEND1, BCM84891L_VEND_4110, 0x0001U);
	bcm84891l_wr(priv, MDIO_MMD_VEND1, BCM84891L_VEND_4111, 0x0001U);
	bcm84891l_wr(priv, MDIO_MMD_VEND1, BCM84891L_VEND_4113, 0x1002U);

	/* Configure XFI host SerDes interface (mailbox 0x8017) */
	ret = bcm84891l_mbox_cmd(priv, BCM84891L_CMD_XFI_CFG,
				 true, 0x0001U, true, 0x0001U,
				 false, 0, false, 0);
	if (ret)
		dev_warn(priv->dev, "BCM84891L XFI mailbox 0x8017 returned %d\n", ret);

	/* Enable force auto-MDIX + Ethernet@Wirespeed (7.0x902f) */
	misc = bcm84891l_rd(priv, MDIO_MMD_AN, BCM84891L_AN_COPPER_MISC);
	if (misc >= 0) {
		misc |= BCM84891L_AN_FORCE_AUTO_MDIX | BCM84891L_AN_WIRESPEED_EN;
		bcm84891l_wr(priv, MDIO_MMD_AN, BCM84891L_AN_COPPER_MISC,
			     (u16)misc);
	}

	/* Mandatory MDI pair-swap for Sony NSD-G3000T (0x001b = D-C-B-A) */
	ret = bcm84891l_mbox_cmd(priv, BCM84891L_CMD_PAIR_SWAP,
				 false, 0,
				 true, mdi_pair_swap ? 0x001bU : 0x00e4U,
				 false, 0, false, 0);
	if (ret)
		dev_warn(priv->dev, "BCM84891L pair-swap mailbox 0x8001 returned %d\n",
			 ret);

	/*
	 * Post-init mailbox commands 0x802e & 0x8022(1) (CMD_SET_LED_MODE = 1).
	 * On Sony NSD-G3000T the 10G RJ45 LEDs share the BCM84891L LED3
	 * active-low cathode while their anodes are driven independently by
	 * SoC GPIO 81 (green:lan10g, link) and GPIO 80 (amber:lan10g, link+act).
	 * Mode 1 keeps the PHY firmware from blinking LED3 (holding 1.0xa83b
	 * steady at 0x8400 with LED1..3 CTL=0) so GPIO netdev triggers control
	 * solid link and traffic blink cleanly without beating.
	 */
	(void)bcm84891l_mbox_cmd(priv, BCM84891L_CMD_MISC_802E,
				 true, 0, true, 0, true, 0, false, 0);
	(void)bcm84891l_mbox_cmd(priv, BCM84891L_CMD_SET_LED_MODE,
				 true, 1, false, 0, false, 0, false, 0);
	bcm84891l_wr(priv, MDIO_MMD_PMAPMD, BCM84891L_PMD_LED_CTRL, 0x8400U);

	/* Clear super-isolate bit (30.0x401c BIT(8)) */
	ret = bcm84891l_clear_super_isolate(priv);
	if (ret)
		dev_warn(priv->dev, "BCM84891L super-isolate clear warning (%d)\n", ret);

	ver = bcm84891l_rd(priv, MDIO_MMD_VEND1, BCM84891L_FW_VER);
	xg->fw_ver = ver >= 0 ? (u16)ver : 0U;
	xg->fw_ready = true;
	bcm84891l_register_hwmon(priv);

	dev_info(priv->dev,
		 "BCM84891L ready (fw_ver=0x%04x, XFI, mdi_pair_swap=%u)\n",
		 xg->fw_ver, mdi_pair_swap ? 1U : 0U);
	return 0;
}

int bcm6858_bcm84891l_poll_link(struct bcm6858_xrdp_priv *priv,
				int *link_out, int *speed_out, int *duplex_out)
{
	struct bcm6858_xgphy *xg = &priv->xgphy;
	int st, aux, spd = SPEED_UNKNOWN, dup = DUPLEX_FULL;
	u32 code;

	if (!xg->present || !xg->fw_ready) {
		if (link_out)
			*link_out = 0;
		if (speed_out)
			*speed_out = SPEED_UNKNOWN;
		if (duplex_out)
			*duplex_out = DUPLEX_UNKNOWN;
		return 0;
	}

	st = bcm84891l_rd(priv, MDIO_MMD_VEND1, BCM84891L_FW_STATUS);
	if (st < 0)
		return st;

	if (!(st & BCM84891L_FW_LINK_UP)) {
		xg->link = 0;
		xg->speed = SPEED_UNKNOWN;
		xg->duplex = DUPLEX_UNKNOWN;
		if (link_out)
			*link_out = 0;
		if (speed_out)
			*speed_out = SPEED_UNKNOWN;
		if (duplex_out)
			*duplex_out = DUPLEX_UNKNOWN;
		return 0;
	}

	code = (st >> BCM84891L_FW_SPEED_SHIFT) & BCM84891L_FW_SPEED_MASK;
	switch (code) {
	case 0:
		spd = SPEED_10;
		break;
	case 1:
		spd = SPEED_2500;
		break;
	case 2:
		spd = SPEED_100;
		break;
	case 3:
		spd = SPEED_5000;
		break;
	case 4:
		spd = SPEED_1000;
		break;
	case 6:
		spd = SPEED_10000;
		break;
	default:
		spd = SPEED_UNKNOWN;
		break;
	}

	if (spd <= SPEED_1000 && spd != SPEED_UNKNOWN) {
		aux = bcm84891l_rd(priv, MDIO_MMD_AN, BCM84891L_AN_AUX_STATUS);
		if (aux >= 0) {
			u32 hcd = (aux >> 8) & 0x7U;

			if (hcd == 3U || hcd == 6U)
				dup = DUPLEX_HALF;
			else
				dup = DUPLEX_FULL;
		}
	}

	xg->link = 1;
	xg->speed = spd;
	xg->duplex = dup;
	if (link_out)
		*link_out = 1;
	if (speed_out)
		*speed_out = spd;
	if (duplex_out)
		*duplex_out = dup;
	return 0;
}
