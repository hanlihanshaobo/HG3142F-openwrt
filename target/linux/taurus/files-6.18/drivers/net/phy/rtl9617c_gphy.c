// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Realtek RTL9617C / Taurus internal quad Gigabit Ethernet PHY driver
 *
 * Configures WRAP_GPHY OCP timeout, handles warm-repatch reset, applies
 * optional eFuse nvmem calibration, chip-revision SRAM patch tables, and
 * revB MCU voltage patch, clears BMCR power-down and page 0x0a43 reg24
 * bit7, and provides internal C22-paged EEE MMD support while preserving
 * Devicetree LED controller settings (page 0x0d04 left untouched).
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/mdio.h>
#include <linux/mfd/syscon.h>
#include <linux/mii.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/nvmem-consumer.h>
#include <linux/of.h>
#include <linux/phy.h>
#include <linux/regmap.h>
#include <linux/unaligned.h>

#include "rtl9617c_gphy_patches.h"

#define RTL9617C_GPHY_PHY_ID		0x001ccac4U

#define RTL9617C_PAGE_SELECT		0x1f
#define RTL9617C_SRAM_ADDR		0x1b
#define RTL9617C_SRAM_DATA		0x1c

#define RTL9617C_GLOBAL_JTAG_ID_PHYS	0xf4320000ULL
#define RTL9617C_WRAP_GPHY_PHYS		0xf4700000ULL
#define RTL9617C_WRAP_GPHY_CTRL12_OFF	0x30
#define RTL9617C_WRAP_OCP_TIMEOUT_MAX	GENMASK(31, 24)
#define RTL9617C_WRAP_GPHY_CTRL13_OFF	0x34
#define RTL9617C_WRAP_PATCH_DONE	BIT(12)

#define RTL9617C_OCP_SRAM_ADDR		0xa436
#define RTL9617C_OCP_SRAM_DATA		0xa438
#define RTL9617C_VPATCH_POLL_MS		1000

#define RTL9617C_VND2_PCS_EEE_ABLE	0xa5c4
#define RTL9617C_VND2_AN_EEE_ADV	0xa5d0
#define RTL9617C_VND2_AN_EEE_LPABLE	0xa5d2

#define RTL9617C_EFUSE_PARAM_SW_PATCH	BIT(0)
#define RTL9617C_EFUSE_PARAM_RC_L	BIT(16)
#define RTL9617C_EFUSE_PARAM_RC_S	BIT(17)
#define RTL9617C_EFUSE_PARAM_R		BIT(18)
#define RTL9617C_EFUSE_PARAM_AMP	BIT(19)
#define RTL9617C_EFUSE_PARAM_500M	BIT(20)

struct rtl9617c_gphy_efuse_port {
	u16 rc_s;
	u16 amp;
	u16 rc_l;
	u16 r;
};

struct rtl9617c_gphy_efuse {
	bool valid;
	u32 param;
	struct rtl9617c_gphy_efuse_port ports[4];
	u16 r_cal_msb;
};

static DEFINE_MUTEX(rtl9617c_gphy_patch_lock);
static bool rtl9617c_gphy_patched;
static bool rtl9617c_gphy_efuse_loaded;
static struct rtl9617c_gphy_efuse rtl9617c_gphy_efuse_data;

static int rtl9617c_gphy_read_page(struct phy_device *phydev)
{
	return __phy_read(phydev, RTL9617C_PAGE_SELECT);
}

static int rtl9617c_gphy_write_page(struct phy_device *phydev, int page)
{
	return __phy_write(phydev, RTL9617C_PAGE_SELECT, page);
}

static int rtl9617c_gphy_read_vnd2_unlocked(struct phy_device *phydev, u16 reg)
{
	int oldpage, ret;

	oldpage = __phy_read(phydev, RTL9617C_PAGE_SELECT);
	if (oldpage < 0)
		return oldpage;

	ret = __phy_write(phydev, RTL9617C_PAGE_SELECT, reg >> 4);
	if (ret < 0)
		goto restore;

	ret = __phy_read(phydev, 16 + ((reg & 0xf) >> 1));
restore:
	__phy_write(phydev, RTL9617C_PAGE_SELECT, oldpage);
	return ret;
}

static int rtl9617c_gphy_write_vnd2_unlocked(struct phy_device *phydev, u16 reg,
					     u16 val)
{
	int oldpage, ret;

	oldpage = __phy_read(phydev, RTL9617C_PAGE_SELECT);
	if (oldpage < 0)
		return oldpage;

	ret = __phy_write(phydev, RTL9617C_PAGE_SELECT, reg >> 4);
	if (ret < 0)
		goto restore;

	ret = __phy_write(phydev, 16 + ((reg & 0xf) >> 1), val);
restore:
	__phy_write(phydev, RTL9617C_PAGE_SELECT, oldpage);
	return ret;
}

static int rtl9617c_gphy_map_vnd2_mmd(int devnum, u16 regnum, u16 *vnd2_reg)
{
	if (devnum == MDIO_MMD_PCS && regnum == MDIO_PCS_EEE_ABLE)
		*vnd2_reg = RTL9617C_VND2_PCS_EEE_ABLE;
	else if (devnum == MDIO_MMD_AN && regnum == MDIO_AN_EEE_ADV)
		*vnd2_reg = RTL9617C_VND2_AN_EEE_ADV;
	else if (devnum == MDIO_MMD_AN && regnum == MDIO_AN_EEE_LPABLE)
		*vnd2_reg = RTL9617C_VND2_AN_EEE_LPABLE;
	else
		return -EOPNOTSUPP;

	return 0;
}

static int rtl9617c_gphy_read_mmd(struct phy_device *phydev, int devnum,
				   u16 regnum)
{
	u16 vnd2_reg;

	if (rtl9617c_gphy_map_vnd2_mmd(devnum, regnum, &vnd2_reg))
		return -EOPNOTSUPP;

	return rtl9617c_gphy_read_vnd2_unlocked(phydev, vnd2_reg);
}

static int rtl9617c_gphy_write_mmd(struct phy_device *phydev, int devnum,
				    u16 regnum, u16 val)
{
	u16 vnd2_reg;

	if (rtl9617c_gphy_map_vnd2_mmd(devnum, regnum, &vnd2_reg))
		return -EOPNOTSUPP;

	if (devnum == MDIO_MMD_AN && regnum == MDIO_AN_EEE_LPABLE)
		return -EOPNOTSUPP;

	return rtl9617c_gphy_write_vnd2_unlocked(phydev, vnd2_reg, val);
}

static void rtl9617c_gphy_discover_addrs(struct phy_device *phydev,
					 u8 addrs[4])
{
	struct mii_bus *bus = phydev->mdio.bus;
	unsigned int n = 0;
	int addr;

	for (addr = 0; addr < PHY_MAX_ADDR && n < 4; addr++) {
		struct phy_device *p = mdiobus_get_phy(bus, addr);

		if (p && p->phy_id == RTL9617C_GPHY_PHY_ID)
			addrs[n++] = addr;
	}

	if (n < 4) {
		u8 base = (phydev->mdio.addr >= 1 && phydev->mdio.addr <= 4) ?
			  1 : (phydev->mdio.addr & ~0x3U);

		for (n = 0; n < 4; n++)
			addrs[n] = base + n;
	}
}

static int rtl9617c_gphy_bus_modify(struct mii_bus *bus, u8 addr, u16 reg,
				    u16 mask, u16 set)
{
	int val, ret;

	mutex_lock(&bus->mdio_lock);
	val = __mdiobus_read(bus, addr, reg);
	if (val < 0)
		ret = val;
	else
		ret = __mdiobus_write(bus, addr, reg, (val & ~mask) | set);
	mutex_unlock(&bus->mdio_lock);

	return ret;
}

static int rtl9617c_gphy_bus_read_paged(struct mii_bus *bus, u8 addr,
					u16 page, u16 reg)
{
	int ret;

	mutex_lock(&bus->mdio_lock);
	ret = __mdiobus_write(bus, addr, RTL9617C_PAGE_SELECT, page);
	if (ret >= 0)
		ret = __mdiobus_read(bus, addr, reg);
	__mdiobus_write(bus, addr, RTL9617C_PAGE_SELECT, 0);
	mutex_unlock(&bus->mdio_lock);

	return ret;
}

static void rtl9617c_gphy_bus_write_paged(struct mii_bus *bus, u8 addr,
					  u16 page, u16 reg, u16 val)
{
	mutex_lock(&bus->mdio_lock);
	__mdiobus_write(bus, addr, RTL9617C_PAGE_SELECT, page);
	__mdiobus_write(bus, addr, reg, val);
	__mdiobus_write(bus, addr, RTL9617C_PAGE_SELECT, 0);
	mutex_unlock(&bus->mdio_lock);
}

static int rtl9617c_gphy_bus_modify_paged(struct mii_bus *bus, u8 addr,
					  u16 page, u16 reg, u16 mask, u16 set)
{
	int val, ret;

	mutex_lock(&bus->mdio_lock);
	ret = __mdiobus_write(bus, addr, RTL9617C_PAGE_SELECT, page);
	if (ret < 0)
		goto out;
	val = __mdiobus_read(bus, addr, reg);
	if (val < 0) {
		ret = val;
		goto out;
	}
	ret = __mdiobus_write(bus, addr, reg, (val & ~mask) | set);
out:
	__mdiobus_write(bus, addr, RTL9617C_PAGE_SELECT, 0);
	mutex_unlock(&bus->mdio_lock);

	return ret;
}

static void rtl9617c_gphy_bus_write_sram(struct mii_bus *bus, u8 addr,
					 u16 sram_addr, u16 val)
{
	mutex_lock(&bus->mdio_lock);
	__mdiobus_write(bus, addr, RTL9617C_PAGE_SELECT, 0x0a43);
	__mdiobus_write(bus, addr, RTL9617C_SRAM_ADDR, sram_addr);
	__mdiobus_write(bus, addr, RTL9617C_SRAM_DATA, val);
	__mdiobus_write(bus, addr, RTL9617C_PAGE_SELECT, 0);
	mutex_unlock(&bus->mdio_lock);
}

static void *rtl9617c_read_nvmem_pair(struct phy_device *phydev,
				      struct device_node *start,
				      const char *primary,
				      const char *fallback, size_t *len)
{
	struct device_node *np = of_node_get(start);
	int depth;

	for (depth = 0; np && depth < 4; depth++) {
		struct nvmem_cell *cell;
		const char *cell_name = primary;
		void *buf;

		cell = of_nvmem_cell_get(np, primary);
		if (IS_ERR(cell) && PTR_ERR(cell) != -EPROBE_DEFER && fallback) {
			cell_name = fallback;
			cell = of_nvmem_cell_get(np, fallback);
		}
		if (PTR_ERR(cell) == -EPROBE_DEFER) {
			int state = driver_deferred_probe_check_state(&phydev->mdio.dev);

			of_node_put(np);
			if (state == -EPROBE_DEFER)
				return ERR_PTR(-EPROBE_DEFER);
			phydev_warn(phydev,
				    "GPHY OTP nvmem cell '%s' unavailable (%d), continuing without eFuse calibration\n",
				    cell_name, state);
			return NULL;
		}
		if (!IS_ERR(cell)) {
			buf = nvmem_cell_read(cell, len);
			nvmem_cell_put(cell);
			of_node_put(np);
			if (!IS_ERR(buf))
				return buf;
			return NULL;
		}
		np = of_get_next_parent(np);
	}
	of_node_put(np);

	return NULL;
}

static int rtl9617c_load_efuse_once(struct phy_device *phydev)
{
	struct device_node *np = phydev->mdio.dev.of_node;
	typeof(rtl9617c_gphy_efuse_data) tmp = {};
	void *buf;
	size_t len = 0;
	unsigned int i;

	if (rtl9617c_gphy_efuse_loaded || !np)
		return 0;

	buf = rtl9617c_read_nvmem_pair(phydev, np, "param", "phy_param", &len);
	if (IS_ERR(buf))
		return PTR_ERR(buf);

	if (!buf) {
		rtl9617c_gphy_efuse_loaded = true;
		return 0;
	}
	if (len >= 4) {
		tmp.param = get_unaligned_le32(buf);
		tmp.valid = true;
	}
	kfree(buf);

	if (!tmp.valid) {
		rtl9617c_gphy_efuse_loaded = true;
		return 0;
	}

	buf = rtl9617c_read_nvmem_pair(phydev, np, "calibration", "calib", &len);
	if (IS_ERR(buf))
		return PTR_ERR(buf);
	if (buf) {
		if (len >= 32) {
			const u8 *p = buf;

			for (i = 0; i < 4; i++, p += 8) {
				tmp.ports[i].rc_s = get_unaligned_le16(p);
				tmp.ports[i].amp = get_unaligned_le16(p + 2);
				tmp.ports[i].rc_l = get_unaligned_le16(p + 4);
				tmp.ports[i].r = get_unaligned_le16(p + 6);
			}
		} else {
			tmp.valid = false;
		}
		kfree(buf);
	} else {
		tmp.valid = false;
	}

	if (!tmp.valid) {
		rtl9617c_gphy_efuse_loaded = true;
		return 0;
	}

	buf = rtl9617c_read_nvmem_pair(phydev, np, "phy_patch", "patch", &len);
	if (IS_ERR(buf))
		return PTR_ERR(buf);
	if (buf) {
		if (len >= 16)
			tmp.r_cal_msb =
				get_unaligned_le16((const u8 *)buf + 14);
		kfree(buf);
	}

	rtl9617c_gphy_efuse_data = tmp;
	rtl9617c_gphy_efuse_loaded = true;

	phydev_info(phydev, "GPHY OTP calibration enabled (param=0x%08x)\n",
		    rtl9617c_gphy_efuse_data.param);
	return 0;
}

static bool rtl9617c_is_rev_a(void)
{
	struct regmap *glb;
	void __iomem *jtag;
	u32 id = 0;

	glb = syscon_regmap_lookup_by_compatible("realtek,taurus-soc");
	if (!IS_ERR(glb) && regmap_read(glb, 0, &id) == 0)
		return ((id >> 28) & 0xfU) == 0U;

	jtag = ioremap(RTL9617C_GLOBAL_JTAG_ID_PHYS, 4);
	if (!jtag)
		return false;

	id = readl(jtag);
	iounmap(jtag);

	return ((id >> 28) & 0xfU) == 0U;
}

static void rtl9617c_gphy_bus_apply_efuse(struct mii_bus *bus, u8 addr,
					  int slot)
{
	const struct rtl9617c_gphy_efuse *ef = &rtl9617c_gphy_efuse_data;
	const struct rtl9617c_gphy_efuse_port *pe;
	u32 param = ef->param;

	if (!ef->valid || (param & RTL9617C_EFUSE_PARAM_SW_PATCH) ||
	    slot < 0 || slot >= 4)
		return;

	pe = &ef->ports[slot];

	if (param & RTL9617C_EFUSE_PARAM_RC_L) {
		rtl9617c_gphy_bus_write_paged(bus, addr, 0x0bcd, 22, pe->rc_l);
		rtl9617c_gphy_bus_write_paged(bus, addr, 0x0bcd, 23, pe->rc_l);
		rtl9617c_gphy_bus_write_sram(bus, addr, 0x8330, pe->rc_l);
	}

	if (param & RTL9617C_EFUSE_PARAM_RC_S)
		rtl9617c_gphy_bus_write_sram(bus, addr, 0x8332, pe->rc_s);

	if (param & RTL9617C_EFUSE_PARAM_R) {
		u16 r = pe->r;
		u16 msb = ef->r_cal_msb >> (slot * 4);
		u16 r0 = (r & 0xfU) | (((msb >> 0) & 0x1U) << 4);
		u16 r1 = ((r >> 4) & 0xfU) | (((msb >> 1) & 0x1U) << 4);
		u16 r2 = ((r >> 8) & 0xfU) | (((msb >> 2) & 0x1U) << 4);
		u16 r3 = ((r >> 12) & 0xfU) | (((msb >> 3) & 0x1U) << 4);
		u16 v0 = (r1 << 8) | r0;
		u16 v1 = (r3 << 8) | r2;

		rtl9617c_gphy_bus_write_paged(bus, addr, 0x0bcf, 21, v0);
		rtl9617c_gphy_bus_write_paged(bus, addr, 0x0bcf, 20, v1);
		rtl9617c_gphy_bus_write_paged(bus, addr, 0x0bcf, 19, v0);
		rtl9617c_gphy_bus_write_paged(bus, addr, 0x0bcf, 18, v1);
	}

	if (param & RTL9617C_EFUSE_PARAM_AMP)
		rtl9617c_gphy_bus_write_paged(bus, addr, 0x0bca, 22, pe->amp);

	rtl9617c_gphy_bus_modify_paged(bus, addr, 0x0a4a, 17, BIT(8),
				       (param & RTL9617C_EFUSE_PARAM_500M) ?
				       0 : BIT(8));
}

static unsigned int
rtl9617c_gphy_apply_voltage_patch(struct phy_device *phydev,
				  struct mii_bus *bus, const u8 addrs[4])
{
	unsigned int patched = 0;
	unsigned int i, j;

	for (i = 0; i < 4; i++) {
		u8 addr = addrs[i];
		unsigned long deadline;
		bool ready = false;
		int val = 0;

		/* Request MCU patch mode (OCP 0xb820 bit 4) */
		rtl9617c_gphy_bus_modify_paged(bus, addr, 0x0b82, 16, 0,
					       BIT(4));

		/* Poll OCP 0xb800 bit 6 until MCU enters patch-ready state */
		deadline = jiffies + msecs_to_jiffies(RTL9617C_VPATCH_POLL_MS);
		do {
			val = rtl9617c_gphy_bus_read_paged(bus, addr, 0x0b80,
							   16);
			if (val >= 0 && (val & BIT(6))) {
				ready = true;
				break;
			}
			usleep_range(1000, 1200);
		} while (time_before(jiffies, deadline));

		if (!ready) {
			phydev_warn(phydev,
				    "GPHY addr %u: voltage patch start timeout (0xb800=0x%04x)\n",
				    addr, val >= 0 ? val : 0);
			rtl9617c_gphy_bus_modify_paged(bus, addr, 0x0b82, 16,
						       BIT(4), 0);
			continue;
		}

		/*
		 * Enable MCU patch RAM write mode (SRAM 0x802b=0x6701,
		 * 0xb820=0x0090) and stream the 61-entry revB voltage patch.
		 * Keep page 0x0a43 selected across the burst so consecutive
		 * 0xa438 writes auto-increment SRAM addresses.
		 */
		mutex_lock(&bus->mdio_lock);
		__mdiobus_write(bus, addr, RTL9617C_PAGE_SELECT, 0x0a43);
		__mdiobus_write(bus, addr, RTL9617C_SRAM_ADDR, 0x802b);
		__mdiobus_write(bus, addr, RTL9617C_SRAM_DATA, 0x6701);
		__mdiobus_write(bus, addr, RTL9617C_SRAM_ADDR, 0xb820);
		__mdiobus_write(bus, addr, RTL9617C_SRAM_DATA, 0x0090);

		for (j = 0; j < ARRAY_SIZE(rtl9617c_gphy_vpatch_rev_b); j++) {
			u16 ocp = rtl9617c_gphy_vpatch_rev_b[j].ocp;
			u16 val_j = rtl9617c_gphy_vpatch_rev_b[j].val;

			if (ocp == RTL9617C_OCP_SRAM_ADDR)
				__mdiobus_write(bus, addr, RTL9617C_SRAM_ADDR,
						val_j);
			else if (ocp == RTL9617C_OCP_SRAM_DATA)
				__mdiobus_write(bus, addr, RTL9617C_SRAM_DATA,
						val_j);
		}
		__mdiobus_write(bus, addr, RTL9617C_PAGE_SELECT, 0);
		mutex_unlock(&bus->mdio_lock);

		/* Clear OCP 0xa432 (page 0x0a43 reg 17) bit 6 */
		rtl9617c_gphy_bus_modify_paged(bus, addr, 0x0a43, 17, BIT(6),
					       0);

		/* Release MCU patch mode (OCP 0xb820 bits 4 and 7) */
		rtl9617c_gphy_bus_modify_paged(bus, addr, 0x0b82, 16,
					       BIT(4) | BIT(7), 0);

		/* Poll OCP 0xb800 bit 6 until MCU exits patch mode */
		ready = false;
		deadline = jiffies + msecs_to_jiffies(RTL9617C_VPATCH_POLL_MS);
		do {
			val = rtl9617c_gphy_bus_read_paged(bus, addr, 0x0b80,
							   16);
			if (val >= 0 && !(val & BIT(6))) {
				ready = true;
				break;
			}
			usleep_range(1000, 1200);
		} while (time_before(jiffies, deadline));

		if (!ready) {
			phydev_warn(phydev,
				    "GPHY addr %u: voltage patch end timeout (0xb800=0x%04x)\n",
				    addr, val >= 0 ? val : 0);
			continue;
		}

		patched++;
	}

	return patched;
}

static void rtl9617c_gphy_apply_global_patch(struct phy_device *phydev,
					     const u8 addrs[4])
{
	const struct rtl9617c_gphy_patch_entry *tbl;
	struct mii_bus *bus = phydev->mdio.bus;
	void __iomem *wrap;
	unsigned int vpatched = 0;
	unsigned int len, i;
	u32 wrap12, wrap13;
	bool rev_a;

	if (rtl9617c_gphy_patched)
		return;

	wrap = ioremap(RTL9617C_WRAP_GPHY_PHYS, 0x40);
	if (!wrap)
		return;

	/* Maximize internal GPHY OCP timeout (default 0x1f -> 0xff) per SDK */
	wrap12 = readl(wrap + RTL9617C_WRAP_GPHY_CTRL12_OFF);
	writel(wrap12 | RTL9617C_WRAP_OCP_TIMEOUT_MAX,
	       wrap + RTL9617C_WRAP_GPHY_CTRL12_OFF);

	wrap13 = readl(wrap + RTL9617C_WRAP_GPHY_CTRL13_OFF);
	if (wrap13 & RTL9617C_WRAP_PATCH_DONE) {
		for (i = 0; i < 4; i++) {
			rtl9617c_gphy_bus_write_paged(bus, addrs[i],
						      0x0a40, 16, 0x1940);
			rtl9617c_gphy_bus_write_paged(bus, addrs[i],
						      0x0c41, 20, 0x0001);
			if (i < 3)
				usleep_range(1000, 1200);
			else
				usleep_range(10000, 12000);
		}
	}

	/* Apply OTP eFuse calibration to all 4 GPHY slots before SRAM patch */
	for (i = 0; i < 4; i++)
		rtl9617c_gphy_bus_apply_efuse(bus, addrs[i], i);

	rev_a = rtl9617c_is_rev_a();
	tbl = rev_a ? rtl9617c_gphy_patch_rev_a : rtl9617c_gphy_patch_rev_b;
	len = rev_a ? ARRAY_SIZE(rtl9617c_gphy_patch_rev_a) :
		      ARRAY_SIZE(rtl9617c_gphy_patch_rev_b);

	for (i = 0; i < len; i++) {
		unsigned int idx = clamp_t(unsigned int, tbl[i].port, 1U, 4U) - 1U;

		rtl9617c_gphy_bus_write_paged(bus, addrs[idx], tbl[i].page,
					      tbl[i].reg, tbl[i].val);
	}

	writel(wrap13 | RTL9617C_WRAP_PATCH_DONE,
	       wrap + RTL9617C_WRAP_GPHY_CTRL13_OFF);
	iounmap(wrap);

	/* Wake all 4 PHYs so internal MCUs can accept the revB voltage patch */
	for (i = 0; i < 4; i++)
		rtl9617c_gphy_bus_modify(bus, addrs[i], MII_BMCR,
					 BMCR_PDOWN, 0);

	if (!rev_a)
		vpatched = rtl9617c_gphy_apply_voltage_patch(phydev, bus,
							     addrs);

	/*
	 * Power down all 4 PHYs per SDK exit sequence; each attached port's
	 * config_init() powers itself back up while unused ports stay down.
	 */
	for (i = 0; i < 4; i++)
		rtl9617c_gphy_bus_modify(bus, addrs[i], MII_BMCR,
					 0, BMCR_PDOWN);

	rtl9617c_gphy_patched = true;
	phydev_info(phydev,
		    "RTL9617C quad GPHY patched (%s, %u entries, ocp_timeout 0x%02lx->0xff%s%u/4)\n",
		    rev_a ? "revA" : "revB", len,
		    (unsigned long)((wrap12 >> 24) & 0xffU),
		    rev_a ? ", vpatch skip " : ", vpatch ",
		    vpatched);
}

static int rtl9617c_gphy_config_init(struct phy_device *phydev)
{
	u8 addrs[4] = { };
	int ret;

	mutex_lock(&rtl9617c_gphy_patch_lock);
	ret = rtl9617c_load_efuse_once(phydev);
	if (ret) {
		mutex_unlock(&rtl9617c_gphy_patch_lock);
		return ret;
	}
	rtl9617c_gphy_discover_addrs(phydev, addrs);
	rtl9617c_gphy_apply_global_patch(phydev, addrs);
	mutex_unlock(&rtl9617c_gphy_patch_lock);

	/* Ensure BMCR power-down is cleared and leave page 0x0d04 DT LEDs alone */
	phy_modify(phydev, MII_BMCR, BMCR_PDOWN, 0);
	usleep_range(1000, 1200);

	/* Clear page 0x0a43 reg 24 bit 7 per SDK internal GPHY init */
	phy_modify_paged(phydev, 0x0a43, 24, BIT(7), 0);

	phy_write(phydev, RTL9617C_PAGE_SELECT, 0);

	return 0;
}

static int rtl9617c_gphy_set_loopback(struct phy_device *phydev, bool enable,
				      int speed)
{
	if (enable) {
		if (!speed && phydev->speed == SPEED_UNKNOWN)
			speed = SPEED_1000;
		if (phydev->duplex == DUPLEX_UNKNOWN)
			phydev->duplex = DUPLEX_FULL;
	}

	return genphy_loopback(phydev, enable, speed);
}

static struct phy_driver rtl9617c_gphy_drvs[] = {
	{
		PHY_ID_MATCH_EXACT(RTL9617C_GPHY_PHY_ID),
		.name		= "Realtek RTL9617C Quad GPHY",
		.config_init	= rtl9617c_gphy_config_init,
		.config_aneg	= genphy_config_aneg,
		.read_status	= genphy_read_status,
		.suspend	= genphy_suspend,
		.resume		= genphy_resume,
		.set_loopback	= rtl9617c_gphy_set_loopback,
		.read_page	= rtl9617c_gphy_read_page,
		.write_page	= rtl9617c_gphy_write_page,
		.read_mmd	= rtl9617c_gphy_read_mmd,
		.write_mmd	= rtl9617c_gphy_write_mmd,
	},
};

module_phy_driver(rtl9617c_gphy_drvs);

static const struct mdio_device_id __maybe_unused rtl9617c_gphy_tbl[] = {
	{ PHY_ID_MATCH_EXACT(RTL9617C_GPHY_PHY_ID) },
	{ }
};
MODULE_DEVICE_TABLE(mdio, rtl9617c_gphy_tbl);

MODULE_DESCRIPTION("Realtek RTL9617C internal quad Gigabit PHY driver");
MODULE_LICENSE("GPL");
