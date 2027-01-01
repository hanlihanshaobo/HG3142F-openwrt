// SPDX-License-Identifier: GPL-2.0-only
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/phy.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/string.h>
#include <linux/sysfs.h>

#define TAURUS_GLOBAL_BASE		0xf4320000UL
#define TAURUS_GLOBAL_SIZE		0x1000UL

#define TAURUS_SDS_RESET		0x00
#define TAURUS_SDS_RESET_DP		BIT(0)
#define TAURUS_SDS_MODE			0x04
#define TAURUS_SDS_MODE_SEL		GENMASK(4, 0)
#define TAURUS_SDS_MODE_SEL_SGMII	0x02
#define TAURUS_SDS_MODE_SEL_2500BASEX	0x12
#define TAURUS_SDS_CH_ABILITY(n)	(0x08 + (n) * 4)
#define TAURUS_SDS_CH_ABILITY_MASK	GENMASK(16, 0)
#define TAURUS_SDS_MISC			0x18
#define TAURUS_SDS_MISC_CFG_FB_ON	BIT(1)
#define TAURUS_SDS_LANES		4
#define TAURUS_SDS_ABILITY_SGMII_10	0x4cf4
#define TAURUS_SDS_ABILITY_SGMII_100	0x4cf5
#define TAURUS_SDS_ABILITY_SGMII_1000	0x4cf6
#define TAURUS_SDS_ABILITY_2500BASEX	0x5cf5
#define TAURUS_SDS_IF_STATUS		0x34
#define TAURUS_SDS_IND_CMD		0x4c
#define TAURUS_SDS_IND_CMD_ACCESS	BIT(31)
#define TAURUS_SDS_IND_CMD_WRITE	BIT(30)
#define TAURUS_SDS_IND_CMD_ADDR		GENMASK(15, 0)
#define TAURUS_SDS_IND_DATA		0x50
#define TAURUS_SDS_IND_RDATA		0x54
#define TAURUS_SDS_STATUS		0x58
#define TAURUS_SDS_STATUS_CLK_READY	BIT(13)
#define TAURUS_SDS_PMA_CTRL		0x160
/* Stock ca-ne.ko aal_sds_mode_set encodes (reg=5 << 27) | (page=0x20 << 21) -> 0x405 */
#define TAURUS_SDS_PMA_CTRL_CANE	0x405
#define TAURUS_SDS_PMA_CTRL_INIT	0x009f
#define TAURUS_SDS_REG_P0_R2		0x02
#define TAURUS_SDS_REG_P0_R2_NWAY	BIT(8)
#define TAURUS_SDS_REG_P1_R30		0x3e
#define TAURUS_SDS_REG_P5_R1		0xa1
#define TAURUS_SDS_REG_P6_R13		0xcd
#define TAURUS_SDS_REG_P7_R17		0xf1
#define TAURUS_SDS_PAGE_REGS		32
#define TAURUS_SDS_WRITE_DELAY_US	10
#define TAURUS_SDS_CLK_POLL_US		(10 * USEC_PER_MSEC)
#define TAURUS_SDS_CLK_TIMEOUT_US	(1500 * USEC_PER_MSEC)
#define TAURUS_SDS_SETTLE_MS		400

#define TAURUS_LANE_CTRL_PCIE_USB3_SEL	BIT(24)
#define TAURUS_LANE_CTRL_SGMII_SEL	GENMASK(26, 25)
#define TAURUS_LANE_CTRL_SGMII_1G	FIELD_PREP(TAURUS_LANE_CTRL_SGMII_SEL, 1)
#define TAURUS_LANE_CTRL_SGMII_2500	FIELD_PREP(TAURUS_LANE_CTRL_SGMII_SEL, 2)
#define TAURUS_LANE_SGMII_MISC		0x0c
#define TAURUS_LANE_SGMII_MISC_INIT	0x30
#define TAURUS_LANE_SGMII_PCS		0x10
#define TAURUS_LANE_SGMII_PCS_INIT	0x34200248
#define TAURUS_LANE_PCS_SDS_MODE	GENMASK(6, 2)
#define TAURUS_LANE_PCS_ABILITY		GENMASK(25, 9)
#define TAURUS_LANE_PCS_SPEED		GENMASK(28, 26)
#define TAURUS_LANE_PCS_SPDUP_INI	BIT(29)
#define TAURUS_LANE_RESET_DPHY_SGMII	BIT(5)
#define TAURUS_LANE_RESET_SGMII		BIT(8)
#define TAURUS_LANE_POWER_S3_ISOLATE	BIT(5)
#define TAURUS_LANE_POWER_S3_USB3	BIT(13)
#define TAURUS_LANE_POWER_S3_PCIE2	BIT(14)
#define TAURUS_LANE_POWER_S3_ISO_ANA_B	BIT(19)
#define TAURUS_LANE_POWER_S3_CA09PC_EN	BIT(30)
#define TAURUS_LANE_POWER_S3_CA33PC_EN	BIT(31)
#define TAURUS_LANE_POWER_S3_ON		(TAURUS_LANE_POWER_S3_CA33PC_EN | \
					 TAURUS_LANE_POWER_S3_CA09PC_EN | \
					 TAURUS_LANE_POWER_S3_ISO_ANA_B)
#define TAURUS_LANE_POWER_S3_CLR	(TAURUS_LANE_POWER_S3_PCIE2 | \
					 TAURUS_LANE_POWER_S3_USB3 | \
					 TAURUS_LANE_POWER_S3_ISOLATE)
#define TAURUS_LANE_TX_CTRL		0x1c
#define TAURUS_LANE_TX_IDLE		0x5359
#define TAURUS_LANE_ANALOG_BANK_1000	0x200
#define TAURUS_LANE_ANALOG_BANK_2500	0x400

struct taurus_sds_page {
	u16 page;
	u16 val[TAURUS_SDS_PAGE_REGS];
};

struct taurus_lane_reg {
	u16 offset;
	u32 mask;
	u32 val;
};

struct taurus_serdes_mode {
	phy_interface_t interface;
	u32 ability;
	u32 sds_mode;
	int speed;
	const struct taurus_sds_page *pages;
	unsigned int num_pages;
};

enum taurus_serdes_target {
	TAURUS_SERDES_BOTH = 0,
	TAURUS_SERDES_LANE_P4,
	TAURUS_SERDES_SDS_P6,
};

enum taurus_p6_fpga_mode {
	TAURUS_P6_FPGA_PANGO = 0,
	TAURUS_P6_FPGA_PANGO_FORCE,
	TAURUS_P6_FPGA_CANE,
};

struct taurus_serdes {
	struct device *dev;
	struct regmap *glb;
	u32 ctrl_off;
	u32 reset_off;
	u32 power_off;
	void __iomem *sds;
	void __iomem *ctrl;
	void __iomem *reset;
	void __iomem *power;
	void __iomem *analog;
	void __iomem *tx;
	struct mutex lock;
	int speed;
	int sds_speed;
	enum taurus_p6_fpga_mode p6_fpga_mode;
};

struct taurus_serdes_phy {
	struct taurus_serdes *serdes;
	enum taurus_serdes_target target;
	bool cane_fpga;
};

static const struct taurus_sds_page taurus_sds_common[] = {
	{
		.page = 0x21,
		.val = {
			0x4802, 0x0000, 0x0000, 0x0000, 0xf0f0, 0xf0f0, 0xf0f0, 0xf0f0,
			0x0000, 0x0000, 0x0304, 0x0180, 0xffff, 0x0000, 0x0000, 0xf000,
			0x1800, 0xffd0, 0xb87e, 0xe005, 0x0401, 0x1000, 0x4000, 0x0000,
			0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
		},
	},
	{
		.page = 0x36,
		.val = {
			0xff00, 0xff01, 0x0000, 0xff00, 0x0000, 0x0000, 0x0000, 0x0000,
			0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
			0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
			0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
		},
	},
};

static const struct taurus_sds_page taurus_sds_common_cane[] = {
	{
		.page = 0x21,
		.val = {
			0x4802, 0x0000, 0x0000, 0x0000, 0xf0f0, 0xf0f0, 0xf0f0, 0xf0f0,
			0x0000, 0x0000, 0x0304, 0x0180, 0xffff, 0x0000, 0x0000, 0xf000,
			0x1800, 0xffd0, 0xb87e, 0xe005, 0x0401, 0x1000, 0x4000, 0x0000,
			0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
		},
	},
	{
		.page = 0x36,
		.val = {
			0x0000, 0xff00, 0xff01, 0x0000, 0xff00, 0x0000, 0x0000, 0x0000,
			0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
			0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
			0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
		},
	},
};

static const struct taurus_sds_page taurus_sds_sgmii[] = {
	{
		.page = 0x24,
		.val = {
			0x5a65, 0x5230, 0xf0f0, 0xf0fd, 0x0240, 0x878c, 0x01c0, 0x3e00,
			0xd125, 0x2504, 0x4006, 0x2424, 0x4012, 0x4f18, 0x007e, 0x5458,
			0x49b3, 0xf0ae, 0xf060, 0x1e32, 0x200a, 0xfb68, 0x1597, 0xf0f0,
			0xf0f2, 0xf0f0, 0x4098, 0x0100, 0xf0f0, 0x0000, 0xa128, 0xc168,
		},
	},
	{
		.page = 0x25,
		.val = {
			0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
			0x0000, 0x5848, 0xff27, 0xd800, 0x0080, 0x8000, 0x4000, 0x180c,
			0x0804, 0x03fc, 0x07fc, 0x0020, 0xf0ff, 0xffff, 0xffff, 0x3e00,
			0x0000, 0x0500, 0x07ff, 0x0fe8, 0x3fdf, 0x001e, 0x8000, 0x0000,
		},
	},
	{
		.page = 0x39,
		.val = {
			0x0018, 0x11e0, 0x03ff, 0x0417, 0x4000, 0x8000, 0x0000, 0x004e,
			0x1000, 0x4000, 0x0000, 0x0280, 0x0280, 0x8007, 0x0012, 0x490b,
			0x034d, 0x0000, 0xfe00, 0x0000, 0x0005, 0x0000, 0x0000, 0x0000,
			0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
		},
	},
};

static const struct taurus_sds_page taurus_sds_2500basex[] = {
	{
		.page = 0x28,
		.val = {
			0x5a65, 0x6430, 0xf0f0, 0xf0f9, 0x0a40, 0x878c, 0x01c0, 0x3e00,
			0xd125, 0x2544, 0x4002, 0x2424, 0x4012, 0x4f18, 0x007e, 0x5458,
			0x49b3, 0xf0ae, 0xf060, 0x1e32, 0x600a, 0xfb68, 0x1597, 0xf0f0,
			0xf0f2, 0xf0f0, 0x41b8, 0x0100, 0xf0f0, 0x0000, 0xa128, 0x8168,
		},
	},
	{
		.page = 0x29,
		.val = {
			0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
			0x0000, 0x5848, 0xff27, 0xd800, 0x0080, 0x8000, 0x4000, 0x180c,
			0x0804, 0x03fc, 0x86ff, 0x0020, 0xf0ff, 0xffff, 0xffff, 0x3e00,
			0x0000, 0x0500, 0x07ff, 0x0fe8, 0x3fdf, 0x001e, 0x8000, 0x0000,
		},
	},
	{
		.page = 0x3a,
		.val = {
			0x0018, 0x11e0, 0x03ff, 0x0417, 0x4000, 0x8000, 0x0000, 0x0062,
			0x1800, 0x4000, 0x0000, 0x0258, 0x0258, 0x8007, 0x0012, 0x490b,
			0x0208, 0x0000, 0xfe00, 0x0000, 0x0006, 0x0000, 0x0000, 0x0000,
			0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
		},
	},
};

static const struct taurus_lane_reg taurus_lane_1000[] = {
	{ 4, 0x3f, 0x30 },
	{ 12, 0x3e, 0x38 },
	{ 24, 0x1f, 0x1f },
	{ 40, 0x7000, 0x7000 },
	{ 64, ~0U, 0x34aa },
	{ 68, ~0U, 0x88aa },
	{ 72, ~0U, 0x53 },
	{ 124, ~0U, 0x8008 },
	{ 76, 0xf000, 0 },
};

static const struct taurus_lane_reg taurus_lane_2500[] = {
	{ 4, 0x3f, 0x10 },
	{ 12, 0x3e, 0x38 },
	{ 24, 0x1f, 0x1f },
	{ 40, 0x7000, 0x7000 },
	{ 64, ~0U, 0x34aa },
	{ 68, ~0U, 0x88aa },
	{ 72, ~0U, 0x53 },
	{ 124, ~0U, 0x8008 },
	{ 76, 0xf000, 0 },
};

static const struct taurus_serdes_mode taurus_serdes_modes[] = {
	{
		.interface = PHY_INTERFACE_MODE_SGMII,
		.ability = TAURUS_SDS_ABILITY_SGMII_1000,
		.sds_mode = TAURUS_SDS_MODE_SEL_SGMII,
		.speed = SPEED_1000,
		.pages = taurus_sds_sgmii,
		.num_pages = ARRAY_SIZE(taurus_sds_sgmii),
	},
	{
		.interface = PHY_INTERFACE_MODE_SGMII,
		.ability = TAURUS_SDS_ABILITY_SGMII_100,
		.sds_mode = TAURUS_SDS_MODE_SEL_SGMII,
		.speed = SPEED_100,
		.pages = taurus_sds_sgmii,
		.num_pages = ARRAY_SIZE(taurus_sds_sgmii),
	},
	{
		.interface = PHY_INTERFACE_MODE_SGMII,
		.ability = TAURUS_SDS_ABILITY_SGMII_10,
		.sds_mode = TAURUS_SDS_MODE_SEL_SGMII,
		.speed = SPEED_10,
		.pages = taurus_sds_sgmii,
		.num_pages = ARRAY_SIZE(taurus_sds_sgmii),
	},
	{
		.interface = PHY_INTERFACE_MODE_2500BASEX,
		.ability = TAURUS_SDS_ABILITY_2500BASEX,
		.sds_mode = TAURUS_SDS_MODE_SEL_2500BASEX,
		.speed = SPEED_2500,
		.pages = taurus_sds_2500basex,
		.num_pages = ARRAY_SIZE(taurus_sds_2500basex),
	},
};

static void taurus_sds_rmw(void __iomem *reg, u32 mask, u32 val)
{
	writel((readl(reg) & ~mask) | val, reg);
}

static u16 taurus_sds_read(struct taurus_serdes *serdes, u32 addr)
{
	writel(TAURUS_SDS_IND_CMD_ACCESS |
	       FIELD_PREP(TAURUS_SDS_IND_CMD_ADDR, addr),
	       serdes->sds + TAURUS_SDS_IND_CMD);
	usleep_range(TAURUS_SDS_WRITE_DELAY_US, 2 * TAURUS_SDS_WRITE_DELAY_US);
	return readl(serdes->sds + TAURUS_SDS_IND_RDATA) & 0xffff;
}

static void taurus_sds_write(struct taurus_serdes *serdes, u32 addr, u16 val)
{
	writel(val, serdes->sds + TAURUS_SDS_IND_DATA);
	usleep_range(TAURUS_SDS_WRITE_DELAY_US, 2 * TAURUS_SDS_WRITE_DELAY_US);
	writel(TAURUS_SDS_IND_CMD_ACCESS | TAURUS_SDS_IND_CMD_WRITE |
	       FIELD_PREP(TAURUS_SDS_IND_CMD_ADDR, addr),
	       serdes->sds + TAURUS_SDS_IND_CMD);
	usleep_range(TAURUS_SDS_WRITE_DELAY_US, 2 * TAURUS_SDS_WRITE_DELAY_US);
}

static void taurus_sds_write_pages(struct taurus_serdes *serdes,
				   const struct taurus_sds_page *pages,
				   unsigned int num_pages)
{
	unsigned int i, reg;

	for (i = 0; i < num_pages; i++)
		for (reg = 0; reg < TAURUS_SDS_PAGE_REGS; reg++)
			taurus_sds_write(serdes,
					 pages[i].page * TAURUS_SDS_PAGE_REGS + reg,
					 pages[i].val[reg]);
}

static int taurus_sds_configure(struct taurus_serdes *serdes,
				const struct taurus_serdes_mode *mode,
				bool cane_fpga)
{
	const struct taurus_sds_page *common = cane_fpga ?
		taurus_sds_common_cane : taurus_sds_common;
	unsigned int num_common = cane_fpga ?
		ARRAY_SIZE(taurus_sds_common_cane) :
		ARRAY_SIZE(taurus_sds_common);
	u32 pma_addr = cane_fpga ? TAURUS_SDS_PMA_CTRL_CANE :
				   TAURUS_SDS_PMA_CTRL;
	unsigned int lane;
	u32 val;
	int ret;

	taurus_sds_rmw(serdes->sds + TAURUS_SDS_RESET, 0, TAURUS_SDS_RESET_DP);
	taurus_sds_rmw(serdes->sds + TAURUS_SDS_MODE, 0, TAURUS_SDS_MODE_SEL);
	usleep_range(1000, 2000);
	taurus_sds_rmw(serdes->sds + TAURUS_SDS_MODE, TAURUS_SDS_MODE_SEL,
		       mode->sds_mode);
	for (lane = 0; lane < TAURUS_SDS_LANES; lane++)
		taurus_sds_rmw(serdes->sds + TAURUS_SDS_CH_ABILITY(lane),
			       TAURUS_SDS_CH_ABILITY_MASK, mode->ability);
	if (cane_fpga && serdes->p6_fpga_mode == TAURUS_P6_FPGA_CANE)
		taurus_sds_rmw(serdes->sds + TAURUS_SDS_MISC,
			       TAURUS_SDS_MISC_CFG_FB_ON, 0);

	writel(TAURUS_SDS_PMA_CTRL_INIT, serdes->sds + TAURUS_SDS_IND_DATA);
	writel(TAURUS_SDS_IND_CMD_ACCESS | TAURUS_SDS_IND_CMD_WRITE | pma_addr,
	       serdes->sds + TAURUS_SDS_IND_CMD);
	usleep_range(1000, 2000);

	taurus_sds_write_pages(serdes, common, num_common);
	taurus_sds_write_pages(serdes, mode->pages, mode->num_pages);

	taurus_sds_rmw(serdes->sds + TAURUS_SDS_RESET, TAURUS_SDS_RESET_DP, 0);
	ret = readl_poll_timeout(serdes->sds + TAURUS_SDS_STATUS, val,
				 val & TAURUS_SDS_STATUS_CLK_READY,
				 TAURUS_SDS_CLK_POLL_US,
				 TAURUS_SDS_CLK_TIMEOUT_US);
	if (ret) {
		serdes->sds_speed = SPEED_UNKNOWN;
		return ret;
	}
	msleep(TAURUS_SDS_SETTLE_MS);
	serdes->sds_speed = mode->speed;
	return 0;
}

static u32 taurus_lane_pcs(u32 old, int speed)
{
	u32 code, ability, sds_mode;

	switch (speed) {
	case SPEED_2500:
		code = 5;
		ability = 0x1001;
		sds_mode = 0x12;
		break;
	case SPEED_1000:
		code = 2;
		ability = 0x14000 | code;
		sds_mode = 2;
		break;
	case SPEED_100:
		code = 1;
		ability = 0x14000 | code;
		sds_mode = 2;
		break;
	default:
		code = 0;
		ability = 0x14000;
		sds_mode = 2;
		break;
	}

	old &= ~(TAURUS_LANE_PCS_SDS_MODE | TAURUS_LANE_PCS_ABILITY |
		 TAURUS_LANE_PCS_SPEED);
	return old | FIELD_PREP(TAURUS_LANE_PCS_SDS_MODE, sds_mode) |
	       FIELD_PREP(TAURUS_LANE_PCS_ABILITY, ability) |
	       FIELD_PREP(TAURUS_LANE_PCS_SPEED, code) |
	       (speed == SPEED_2500 ? TAURUS_LANE_PCS_SPDUP_INI : 0);
}

static void taurus_glb_rmw(struct taurus_serdes *serdes, u32 off,
			   void __iomem *fallback, u32 mask, u32 val)
{
	if (serdes->glb)
		regmap_update_bits(serdes->glb, off, mask, val);
	else
		taurus_sds_rmw(fallback, mask, val);
}

static void taurus_glb_write(struct taurus_serdes *serdes, u32 off,
			     void __iomem *fallback, u32 val)
{
	if (serdes->glb)
		regmap_write(serdes->glb, off, val);
	else
		writel(val, fallback);
}

static void taurus_lane_rate(struct taurus_serdes *serdes, int speed)
{
	const struct taurus_lane_reg *regs;
	unsigned int bank, count, i;

	if (speed == SPEED_2500) {
		bank = TAURUS_LANE_ANALOG_BANK_2500;
		regs = taurus_lane_2500;
		count = ARRAY_SIZE(taurus_lane_2500);
	} else {
		bank = TAURUS_LANE_ANALOG_BANK_1000;
		regs = taurus_lane_1000;
		count = ARRAY_SIZE(taurus_lane_1000);
	}

	taurus_glb_rmw(serdes, serdes->ctrl_off, serdes->ctrl,
		       TAURUS_LANE_CTRL_SGMII_SEL |
		       TAURUS_LANE_CTRL_PCIE_USB3_SEL, 0);
	taurus_glb_rmw(serdes, serdes->reset_off, serdes->reset,
		       TAURUS_LANE_RESET_DPHY_SGMII | TAURUS_LANE_RESET_SGMII,
		       TAURUS_LANE_RESET_DPHY_SGMII | TAURUS_LANE_RESET_SGMII);
	usleep_range(10, 20);
	taurus_glb_rmw(serdes, serdes->reset_off, serdes->reset,
		       TAURUS_LANE_RESET_DPHY_SGMII | TAURUS_LANE_RESET_SGMII,
		       0);
	usleep_range(10, 20);
	for (i = 0; i < count; i++)
		taurus_sds_rmw(serdes->analog + bank + regs[i].offset,
			       regs[i].mask, regs[i].val);
	taurus_glb_rmw(serdes, serdes->ctrl_off, serdes->ctrl,
		       TAURUS_LANE_CTRL_SGMII_SEL |
		       TAURUS_LANE_CTRL_PCIE_USB3_SEL,
		       speed == SPEED_2500 ? TAURUS_LANE_CTRL_SGMII_2500 :
					     TAURUS_LANE_CTRL_SGMII_1G);
	taurus_glb_rmw(serdes, serdes->ctrl_off + TAURUS_LANE_SGMII_PCS,
		       serdes->ctrl + TAURUS_LANE_SGMII_PCS,
		       TAURUS_LANE_PCS_SDS_MODE | TAURUS_LANE_PCS_ABILITY |
		       TAURUS_LANE_PCS_SPEED |
		       (speed == SPEED_2500 ? TAURUS_LANE_PCS_SPDUP_INI : 0),
		       taurus_lane_pcs(0, speed));
	serdes->speed = speed;
}

static int taurus_serdes_power_on(struct phy *phy)
{
	struct taurus_serdes_phy *sphy = phy_get_drvdata(phy);
	struct taurus_serdes *serdes = sphy->serdes;

	if (sphy->target == TAURUS_SERDES_SDS_P6)
		return 0;

	mutex_lock(&serdes->lock);
	taurus_glb_rmw(serdes, serdes->ctrl_off, serdes->ctrl,
		       TAURUS_LANE_CTRL_SGMII_SEL, TAURUS_LANE_CTRL_SGMII_1G);
	taurus_glb_rmw(serdes, serdes->power_off, serdes->power,
		       TAURUS_LANE_POWER_S3_CLR | TAURUS_LANE_POWER_S3_ON,
		       TAURUS_LANE_POWER_S3_ON);
	writel(TAURUS_LANE_TX_IDLE, serdes->tx + TAURUS_LANE_TX_CTRL);
	taurus_glb_write(serdes, serdes->ctrl_off + TAURUS_LANE_SGMII_MISC,
			 serdes->ctrl + TAURUS_LANE_SGMII_MISC,
			 TAURUS_LANE_SGMII_MISC_INIT);
	taurus_glb_write(serdes, serdes->ctrl_off + TAURUS_LANE_SGMII_PCS,
			 serdes->ctrl + TAURUS_LANE_SGMII_PCS,
			 TAURUS_LANE_SGMII_PCS_INIT);
	serdes->speed = SPEED_UNKNOWN;
	mutex_unlock(&serdes->lock);
	return 0;
}

static int taurus_serdes_power_off(struct phy *phy)
{
	struct taurus_serdes_phy *sphy = phy_get_drvdata(phy);
	struct taurus_serdes *serdes = sphy->serdes;

	if (sphy->target == TAURUS_SERDES_SDS_P6)
		return 0;

	mutex_lock(&serdes->lock);
	taurus_glb_rmw(serdes, serdes->ctrl_off, serdes->ctrl,
		       TAURUS_LANE_CTRL_SGMII_SEL, 0);
	taurus_glb_rmw(serdes, serdes->power_off, serdes->power,
		       TAURUS_LANE_POWER_S3_ON | TAURUS_LANE_POWER_S3_ISOLATE,
		       TAURUS_LANE_POWER_S3_ISOLATE);
	serdes->speed = SPEED_UNKNOWN;
	mutex_unlock(&serdes->lock);
	return 0;
}

static void taurus_p6_fpga_apply_locked(struct taurus_serdes *serdes)
{
	u16 val;

	switch (serdes->p6_fpga_mode) {
	case TAURUS_P6_FPGA_CANE:
		val = taurus_sds_read(serdes, TAURUS_SDS_REG_P6_R13);
		taurus_sds_write(serdes, TAURUS_SDS_REG_P6_R13, val | BIT(3));
		usleep_range(10000, 11000);
		taurus_sds_write(serdes, TAURUS_SDS_REG_P6_R13, val & ~BIT(3));

		val = taurus_sds_read(serdes, TAURUS_SDS_REG_P0_R2);
		taurus_sds_write(serdes, TAURUS_SDS_REG_P0_R2,
				 val & ~TAURUS_SDS_REG_P0_R2_NWAY);

		val = taurus_sds_read(serdes, TAURUS_SDS_REG_P7_R17);
		taurus_sds_write(serdes, TAURUS_SDS_REG_P7_R17, val | 0x000f);
		break;
	case TAURUS_P6_FPGA_PANGO_FORCE:
		val = taurus_sds_read(serdes, TAURUS_SDS_REG_P0_R2);
		taurus_sds_write(serdes, TAURUS_SDS_REG_P0_R2,
				 val & ~TAURUS_SDS_REG_P0_R2_NWAY);

		val = taurus_sds_read(serdes, TAURUS_SDS_REG_P7_R17);
		taurus_sds_write(serdes, TAURUS_SDS_REG_P7_R17, val & ~0x000f);
		break;
	case TAURUS_P6_FPGA_PANGO:
	default:
		/*
		 * Stock ca-ne.ko + serdesInit enables Port 6 SerDes NWAY
		 * (EXTERNAL_VIRTUAL_RGMII_PORT_SERDES_NWAY=1 -> P0_R2 |= BIT(8))
		 * and leaves P7_R17 clear.
		 */
		val = taurus_sds_read(serdes, TAURUS_SDS_REG_P0_R2);
		taurus_sds_write(serdes, TAURUS_SDS_REG_P0_R2,
				 val | TAURUS_SDS_REG_P0_R2_NWAY);

		val = taurus_sds_read(serdes, TAURUS_SDS_REG_P7_R17);
		taurus_sds_write(serdes, TAURUS_SDS_REG_P7_R17, val & ~0x000f);
		break;
	}
}

static int taurus_serdes_reset(struct phy *phy)
{
	struct taurus_serdes_phy *sphy = phy_get_drvdata(phy);
	struct taurus_serdes *serdes = sphy->serdes;

	if (sphy->target != TAURUS_SERDES_SDS_P6 || !sphy->cane_fpga)
		return 0;

	mutex_lock(&serdes->lock);
	taurus_p6_fpga_apply_locked(serdes);
	mutex_unlock(&serdes->lock);
	return 0;
}

static const struct taurus_serdes_mode *
taurus_serdes_find_mode(enum phy_mode mode, int submode)
{
	unsigned int i;

	if (mode != PHY_MODE_ETHERNET)
		return NULL;
	for (i = 0; i < ARRAY_SIZE(taurus_serdes_modes); i++)
		if (taurus_serdes_modes[i].interface == submode)
			return &taurus_serdes_modes[i];
	return NULL;
}

static const struct taurus_serdes_mode *taurus_serdes_find_speed(int speed)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(taurus_serdes_modes); i++)
		if (taurus_serdes_modes[i].speed == speed)
			return &taurus_serdes_modes[i];
	return NULL;
}

static int taurus_serdes_validate(struct phy *phy, enum phy_mode mode,
				  int submode, union phy_configure_opts *opts)
{
	return taurus_serdes_find_mode(mode, submode) ? 0 : -EOPNOTSUPP;
}

static int taurus_serdes_set_mode(struct phy *phy, enum phy_mode mode,
				  int submode)
{
	struct taurus_serdes_phy *sphy = phy_get_drvdata(phy);
	struct taurus_serdes *serdes = sphy->serdes;
	const struct taurus_serdes_mode *m;
	int ret = 0;

	m = taurus_serdes_find_mode(mode, submode);
	if (!m)
		return -EOPNOTSUPP;

	mutex_lock(&serdes->lock);
	if (sphy->target != TAURUS_SERDES_LANE_P4)
		ret = taurus_sds_configure(serdes, m, sphy->cane_fpga);
	if (!ret && sphy->target != TAURUS_SERDES_SDS_P6)
		taurus_lane_rate(serdes, m->speed);
	mutex_unlock(&serdes->lock);
	return ret;
}

static int taurus_serdes_set_speed(struct phy *phy, int speed)
{
	struct taurus_serdes_phy *sphy = phy_get_drvdata(phy);
	struct taurus_serdes *serdes = sphy->serdes;
	const struct taurus_serdes_mode *m;
	int ret = 0;

	m = taurus_serdes_find_speed(speed);
	if (!m)
		return -EINVAL;

	mutex_lock(&serdes->lock);
	if (sphy->target != TAURUS_SERDES_LANE_P4 &&
	    serdes->sds_speed != speed) {
		ret = taurus_sds_configure(serdes, m, sphy->cane_fpga);
		if (!ret && sphy->cane_fpga)
			taurus_p6_fpga_apply_locked(serdes);
	}
	if (!ret && sphy->target != TAURUS_SERDES_SDS_P6 &&
	    serdes->speed != speed)
		taurus_lane_rate(serdes, speed);
	mutex_unlock(&serdes->lock);
	return ret;
}

static const struct phy_ops taurus_serdes_ops = {
	.power_on = taurus_serdes_power_on,
	.power_off = taurus_serdes_power_off,
	.reset = taurus_serdes_reset,
	.set_mode = taurus_serdes_set_mode,
	.set_speed = taurus_serdes_set_speed,
	.validate = taurus_serdes_validate,
	.owner = THIS_MODULE,
};

static int taurus_serdes_register_phy(struct taurus_serdes *serdes,
				      struct device_node *np,
				      enum taurus_serdes_target target)
{
	struct taurus_serdes_phy *sphy;
	struct phy *phy;

	sphy = devm_kzalloc(serdes->dev, sizeof(*sphy), GFP_KERNEL);
	if (!sphy)
		return -ENOMEM;

	sphy->serdes = serdes;
	sphy->target = target;
	sphy->cane_fpga = np && of_property_read_bool(np, "realtek,sds-cane-fpga");

	phy = devm_phy_create(serdes->dev, np, &taurus_serdes_ops);
	if (IS_ERR(phy))
		return PTR_ERR(phy);

	phy_set_drvdata(phy, sphy);
	return 0;
}

static void __iomem *taurus_serdes_map(struct platform_device *pdev,
				       const char *name)
{
	struct resource *res;
	void __iomem *base;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, name);
	if (!res)
		return IOMEM_ERR_PTR(-EINVAL);

	base = devm_ioremap(&pdev->dev, res->start, resource_size(res));
	return base ?: IOMEM_ERR_PTR(-ENOMEM);
}

static const char *taurus_p6_fpga_mode_name(enum taurus_p6_fpga_mode mode)
{
	switch (mode) {
	case TAURUS_P6_FPGA_PANGO_FORCE:
		return "pango-force";
	case TAURUS_P6_FPGA_CANE:
		return "cane";
	case TAURUS_P6_FPGA_PANGO:
	default:
		return "pango";
	}
}

static ssize_t p6_fpga_mode_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct taurus_serdes *serdes = dev_get_drvdata(dev);
	enum taurus_p6_fpga_mode mode;

	mutex_lock(&serdes->lock);
	mode = serdes->p6_fpga_mode;
	mutex_unlock(&serdes->lock);
	return sysfs_emit(buf, "%s\n", taurus_p6_fpga_mode_name(mode));
}

static ssize_t p6_fpga_mode_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct taurus_serdes *serdes = dev_get_drvdata(dev);
	enum taurus_p6_fpga_mode mode;

	if (sysfs_streq(buf, "pango"))
		mode = TAURUS_P6_FPGA_PANGO;
	else if (sysfs_streq(buf, "pango-force"))
		mode = TAURUS_P6_FPGA_PANGO_FORCE;
	else if (sysfs_streq(buf, "cane"))
		mode = TAURUS_P6_FPGA_CANE;
	else
		return -EINVAL;

	mutex_lock(&serdes->lock);
	serdes->p6_fpga_mode = mode;
	if (mode == TAURUS_P6_FPGA_CANE)
		taurus_sds_rmw(serdes->sds + TAURUS_SDS_MISC,
			       TAURUS_SDS_MISC_CFG_FB_ON, 0);
	taurus_p6_fpga_apply_locked(serdes);
	mutex_unlock(&serdes->lock);
	return count;
}
static DEVICE_ATTR_RW(p6_fpga_mode);

static ssize_t p6_status_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct taurus_serdes *serdes = dev_get_drvdata(dev);
	u32 ctrl, iface, lane0, misc, status, stat34;
	u16 p0_r2, p1_r30, p5_r1, p6_r13, p7_r17;
	enum taurus_p6_fpga_mode mode;
	int sds_speed;

	mutex_lock(&serdes->lock);
	mode = serdes->p6_fpga_mode;
	sds_speed = serdes->sds_speed;
	ctrl = readl(serdes->sds + TAURUS_SDS_RESET);
	iface = readl(serdes->sds + TAURUS_SDS_MODE);
	lane0 = readl(serdes->sds + TAURUS_SDS_CH_ABILITY(0));
	misc = readl(serdes->sds + TAURUS_SDS_MISC);
	stat34 = readl(serdes->sds + TAURUS_SDS_IF_STATUS);
	status = readl(serdes->sds + TAURUS_SDS_STATUS);
	p0_r2 = taurus_sds_read(serdes, TAURUS_SDS_REG_P0_R2);
	p1_r30 = taurus_sds_read(serdes, TAURUS_SDS_REG_P1_R30);
	p5_r1 = taurus_sds_read(serdes, TAURUS_SDS_REG_P5_R1);
	p6_r13 = taurus_sds_read(serdes, TAURUS_SDS_REG_P6_R13);
	p7_r17 = taurus_sds_read(serdes, TAURUS_SDS_REG_P7_R17);
	mutex_unlock(&serdes->lock);

	return sysfs_emit(buf,
			  "mode=%s sds_speed=%d ctrl=0x%08x iface=0x%08x lane0=0x%08x misc=0x%08x status=0x%08x stat34=0x%08x\n"
			  "p0_r2=0x%04x p1_r30=0x%04x p5_r1=0x%04x p6_r13=0x%04x p7_r17=0x%04x\n"
			  "clk_ready=%u rx_idle=%u signal_ok=%u link_ok=%u block_lock=%u\n",
			  taurus_p6_fpga_mode_name(mode), sds_speed, ctrl, iface,
			  lane0, misc, status, stat34,
			  p0_r2, p1_r30, p5_r1, p6_r13, p7_r17,
			  !!(status & TAURUS_SDS_STATUS_CLK_READY),
			  !!(p1_r30 & BIT(8)), !!(p1_r30 & BIT(4)),
			  !!(p1_r30 & BIT(0)), !!(p5_r1 & BIT(15)));
}
static DEVICE_ATTR_RO(p6_status);

static struct attribute *taurus_serdes_attrs[] = {
	&dev_attr_p6_fpga_mode.attr,
	&dev_attr_p6_status.attr,
	NULL,
};
ATTRIBUTE_GROUPS(taurus_serdes);

static int taurus_serdes_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct phy_provider *provider;
	struct taurus_serdes *serdes;
	struct device_node *child;
	int ret;

	serdes = devm_kzalloc(dev, sizeof(*serdes), GFP_KERNEL);
	if (!serdes)
		return -ENOMEM;
	serdes->dev = dev;
	serdes->speed = SPEED_UNKNOWN;
	serdes->sds_speed = SPEED_UNKNOWN;
	serdes->p6_fpga_mode = TAURUS_P6_FPGA_PANGO;
	platform_set_drvdata(pdev, serdes);

	serdes->sds = devm_platform_ioremap_resource_byname(pdev, "sds");
	if (IS_ERR(serdes->sds))
		return PTR_ERR(serdes->sds);

	{
		struct resource *r_ctrl, *r_rst, *r_pwr;

		r_ctrl = platform_get_resource_byname(pdev, IORESOURCE_MEM, "lane-ctrl");
		r_rst = platform_get_resource_byname(pdev, IORESOURCE_MEM, "lane-reset");
		r_pwr = platform_get_resource_byname(pdev, IORESOURCE_MEM, "lane-power");
		if (r_ctrl && r_rst && r_pwr &&
		    r_ctrl->start >= TAURUS_GLOBAL_BASE &&
		    r_ctrl->start < TAURUS_GLOBAL_BASE + TAURUS_GLOBAL_SIZE &&
		    r_rst->start >= TAURUS_GLOBAL_BASE &&
		    r_rst->start < TAURUS_GLOBAL_BASE + TAURUS_GLOBAL_SIZE &&
		    r_pwr->start >= TAURUS_GLOBAL_BASE &&
		    r_pwr->start < TAURUS_GLOBAL_BASE + TAURUS_GLOBAL_SIZE) {
			struct regmap *glb;

			glb = syscon_regmap_lookup_by_compatible("realtek,taurus-soc");
			if (!IS_ERR(glb)) {
				serdes->glb = glb;
				serdes->ctrl_off = (u32)(r_ctrl->start - TAURUS_GLOBAL_BASE);
				serdes->reset_off = (u32)(r_rst->start - TAURUS_GLOBAL_BASE);
				serdes->power_off = (u32)(r_pwr->start - TAURUS_GLOBAL_BASE);
			}
		}
	}
	if (!serdes->glb) {
		serdes->ctrl = taurus_serdes_map(pdev, "lane-ctrl");
		if (IS_ERR(serdes->ctrl))
			return PTR_ERR(serdes->ctrl);
		serdes->reset = taurus_serdes_map(pdev, "lane-reset");
		if (IS_ERR(serdes->reset))
			return PTR_ERR(serdes->reset);
		serdes->power = taurus_serdes_map(pdev, "lane-power");
		if (IS_ERR(serdes->power))
			return PTR_ERR(serdes->power);
	}
	serdes->analog = devm_platform_ioremap_resource_byname(pdev, "lane-analog");
	if (IS_ERR(serdes->analog))
		return PTR_ERR(serdes->analog);
	serdes->tx = devm_platform_ioremap_resource_byname(pdev, "lane-tx");
	if (IS_ERR(serdes->tx))
		return PTR_ERR(serdes->tx);

	ret = devm_mutex_init(dev, &serdes->lock);
	if (ret)
		return ret;

	/* Legacy combined PHY matching the parent &serdes node (e.g. PT1500) */
	ret = taurus_serdes_register_phy(serdes, NULL, TAURUS_SERDES_BOTH);
	if (ret)
		return ret;

	/* Optional isolated per-port PHYs for boards using both P4 and P6 */
	for_each_available_child_of_node(dev->of_node, child) {
		enum taurus_serdes_target target;

		if (of_node_name_eq(child, "phy-p4")) {
			target = TAURUS_SERDES_LANE_P4;
		} else if (of_node_name_eq(child, "phy-p6")) {
			target = TAURUS_SERDES_SDS_P6;
		} else {
			continue;
		}

		ret = taurus_serdes_register_phy(serdes, child, target);
		if (ret) {
			of_node_put(child);
			return ret;
		}
	}

	provider = devm_of_phy_provider_register(dev, of_phy_simple_xlate);
	return PTR_ERR_OR_ZERO(provider);
}

static const struct of_device_id taurus_serdes_of_match[] = {
	{ .compatible = "realtek,taurus-serdes" },
	{ }
};
MODULE_DEVICE_TABLE(of, taurus_serdes_of_match);

static struct platform_driver taurus_serdes_driver = {
	.probe = taurus_serdes_probe,
	.driver = {
		.name = "taurus-serdes",
		.of_match_table = taurus_serdes_of_match,
		.dev_groups = taurus_serdes_groups,
	},
};
module_platform_driver(taurus_serdes_driver);

MODULE_DESCRIPTION("Realtek Taurus Ethernet SerDes PHY driver");
MODULE_LICENSE("GPL");
