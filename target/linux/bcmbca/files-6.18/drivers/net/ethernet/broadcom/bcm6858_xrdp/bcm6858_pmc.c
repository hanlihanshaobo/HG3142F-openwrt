// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Broadcom BCM68580 Rev B0 PMC v2 DQM, BPCM, PVT, UBUS4 & Pinmux driver.
 *
 * Pure open-source GPL-2.0-or-later implementation.
 * Uses spinlock-serialized PMC v2 DQM mailbox (0x80200000) so BPCM/PVT
 * transactions never race with running PMC AVS firmware.
 */

#include <linux/bcm6856_xrdp_offload.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/log2.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_reserved_mem.h>
#include <linux/processor.h>
#include <linux/sizes.h>
#include <linux/spinlock.h>

#include "bcm6858_xrdp.h"

/* BIU Coherency Port UBUS-to-BIU Remap Controller (stock bcm_ubus_config) */
#define BCM6858_PHYS_UBUS_REMAP_BIU	0x810a0000UL

/* UBUS4_SYS (0x83000000) port registration registers */
#define UBUS4_SYS_CMD_DATA		0x40U
#define UBUS4_SYS_CMD_CTRL		0x44U
#define UBUS4_SYS_RPL_DATA0		0x50U
#define UBUS4_SYS_RPL_DATA1		0x54U
#define UBUS4_SYS_STATUS		0x58U
#define UBUS4_SYS_STS_BUSY		BIT(30)
#define UBUS4_SYS_STS_RPL_VLD		BIT(31)

/* UBUS4 master block registers */
#define UBUS4_MST_CONG_THRESH		0x00cU
#define UBUS4_MST_ROUTE_BASE		0x200U
#define UBUS4_MST_TOKEN_BASE		0x400U
#define UBUS4_MST_DECODE_WIN0		0x610U
#define UBUS4_MST_DECODE_WIN_STRIDE	0x00cU

struct bcm6858_ubus4_credit {
	u8 slave_id;
	u8 credits;
};

struct bcm6858_ubus4_master_cfg {
	u8 master_id;
	phys_addr_t phys;
	bool remap_ddr;
	bool has_routes;
	u32 routes[4]; /* dst ports 0x20..0x23 (Runner Quads 0..3) */
	u8 num_credits;
	struct bcm6858_ubus4_credit credits[8];
};

static const struct bcm6858_ubus4_master_cfg bcm6858_ubus4_masters[] = {
	/*
	 * USB30 (MST4), SPU2/PDC (MST6), and PCIe0/2 (MST8/MST9) are
	 * non-coherent in DT (no dma-coherent property); keep win0=0 (direct
	 * non-coherent MEMC slave 1) to avoid ARM64 Normal-NC vs CCI-400
	 * cacheable mismatch.
	 */
	{
		.master_id = 4, .phys = 0x83038000UL, .remap_ddr = false,
		.num_credits = 1, .credits = { { 1, 4 } },
	},
	/* SPU2 / PDC (MST6 @ 0x83030000): verified pmc_spu_power_up credits (1,4) -> MEMC */
	{
		.master_id = 6, .phys = 0x83030000UL, .remap_ddr = false,
		.num_credits = 1, .credits = { { 1, 4 } },
	},
	{
		.master_id = 8, .phys = 0x8300c000UL, .remap_ddr = false,
		.num_credits = 4,
		.credits = { { 32, 1 }, { 33, 1 }, { 34, 1 }, { 35, 1 } },
	},
	{
		.master_id = 9, .phys = 0x83014000UL, .remap_ddr = false,
		.num_credits = 4,
		.credits = { { 32, 1 }, { 33, 1 }, { 34, 1 }, { 35, 1 } },
	},
	{
		.master_id = 22, .phys = 0x834ac000UL, .remap_ddr = true,
		.num_credits = 1, .credits = { { 1, 10 } },
	},
	{
		.master_id = 23, .phys = 0x834a4000UL, .remap_ddr = true,
		.has_routes = true,
		.routes = { 0x002U, 0x006U, 0x024U, 0x064U },
		.num_credits = 1, .credits = { { 1, 7 } },
	},
	{
		.master_id = 24, .phys = 0x83464000UL, .remap_ddr = true,
		.has_routes = true,
		.routes = { 0x000U, 0x008U, 0x004U, 0x00cU },
		.num_credits = 1, .credits = { { 1, 9 } },
	},
	{
		.master_id = 25, .phys = 0x83468000UL, .remap_ddr = true,
		.has_routes = true,
		.routes = { 0x001U, 0x009U, 0x005U, 0x00dU },
		.num_credits = 1, .credits = { { 1, 9 } },
	},
	{
		.master_id = 26, .phys = 0x834a0000UL, .remap_ddr = true,
		.has_routes = true,
		.routes = { 0x000U, 0x008U, 0x004U, 0x00cU },
		.num_credits = 1, .credits = { { 2, 10 } },
	},
	{
		.master_id = 32, .phys = 0x83480000UL, .remap_ddr = true,
		.has_routes = true,
		.routes = { 0x009U, 0x209U, 0x109U, 0x309U },
		.num_credits = 6,
		.credits = {
			{ 1, 8 }, { 20, 1 },
			{ 32, 1 }, { 33, 1 }, { 34, 1 }, { 35, 1 },
		},
	},
	{
		.master_id = 33, .phys = 0x83488000UL, .remap_ddr = true,
		.has_routes = true,
		.routes = { 0x009U, 0x209U, 0x109U, 0x309U },
		.num_credits = 6,
		.credits = {
			{ 1, 4 }, { 20, 1 },
			{ 32, 1 }, { 33, 1 }, { 34, 1 }, { 35, 1 },
		},
	},
	{
		.master_id = 34, .phys = 0x83490000UL, .remap_ddr = true,
		.has_routes = true,
		.routes = { 0x008U, 0x208U, 0x108U, 0x308U },
		.num_credits = 6,
		.credits = {
			{ 1, 4 }, { 20, 1 },
			{ 32, 1 }, { 33, 1 }, { 34, 1 }, { 35, 1 },
		},
	},
	{
		.master_id = 35, .phys = 0x83498000UL, .remap_ddr = true,
		.has_routes = true,
		.routes = { 0x008U, 0x208U, 0x108U, 0x308U },
		.num_credits = 6,
		.credits = {
			{ 1, 4 }, { 20, 1 },
			{ 32, 1 }, { 33, 1 }, { 34, 1 }, { 35, 1 },
		},
	},
};

static DEFINE_SPINLOCK(bcm6858_pmc_lock);
static DEFINE_SPINLOCK(bcm6858_gpio_lock);
static void __iomem *g_pmc_base;
static void __iomem *g_ubus4_sys;
static void __iomem *g_gpio_base;
static u8 g_pmc_msg_id = 1;
static bool g_pmc_ready;
static bool g_gpio_early_only = true;
static bool g_biu_remap_inited;
static bool g_wan_powered;
static phys_addr_t g_fpm_phys;
static size_t g_fpm_size;

/*
 * Stock vmlinux-2024.elf bcm_ubus_config() (0xffffffc000430238..0x430304):
 * Neither cferom nor cferam initializes the BIU Coherency Port at 0x810a0000.
 * It MUST be programmed before any UBUS4 master (USB, DMA1/XRDP, PCIe) is
 * remapped to port_id=2 (BIU), otherwise the first DMA burst can hang UBUS4.
 */
static void bcm6858_pmc_biu_coherency_init(void)
{
	void __iomem *biu;

	if (READ_ONCE(g_biu_remap_inited))
		return;

	biu = ioremap(BCM6858_PHYS_UBUS_REMAP_BIU, 0x1000U);
	if (!biu) {
		pr_err("bcm6858_pmc: failed to map BIU coherency port 0x%lx\n",
		       BCM6858_PHYS_UBUS_REMAP_BIU);
		return;
	}

	/* Queue srcpid maps (srcpid 0..7 -> Q0/1, 8..15 -> Q0/2/3/4/3/5) */
	writel_relaxed(0x11110000U, biu + 0x400U);
	writel_relaxed(0x53432000U, biu + 0x404U);
	/* Queue depths (Q0..Q5) */
	writel_relaxed(0x08081010U, biu + 0x480U);
	writel_relaxed(0x00000808U, biu + 0x484U);
	/* Queue thresholds */
	writel_relaxed(0x01000100U, biu + 0x490U);
	writel_relaxed(0x04001000U, biu + 0x494U);
	writel_relaxed(0x10000400U, biu + 0x498U);
	/* Queue CIR & coherency arbiter control */
	writel_relaxed(0x04040101U, biu + 0x4b0U);
	writel_relaxed(0x00000302U, biu + 0x4b4U);
	writel_relaxed(0x00232247U, biu + 0x4c0U);
	wmb();

	iounmap(biu);
	WRITE_ONCE(g_biu_remap_inited, true);
}

static void bcm6858_pmc_detect_fpm_region(void)
{
	struct device_node *xrdp_np, *mem_np;
	struct reserved_mem *rmem;

	if (g_fpm_size)
		return;

	xrdp_np = of_find_compatible_node(NULL, NULL, "brcm,bcm6858-xrdp-enet");
	if (!xrdp_np)
		xrdp_np = of_find_compatible_node(NULL, NULL, "brcm,bcm6858-xrdp");
	if (!xrdp_np)
		return;

	mem_np = of_parse_phandle(xrdp_np, "memory-region", 0);
	of_node_put(xrdp_np);
	if (!mem_np)
		return;

	rmem = of_reserved_mem_lookup(mem_np);
	of_node_put(mem_np);
	if (rmem && rmem->size >= SZ_1M && is_power_of_2(rmem->size)) {
		g_fpm_phys = rmem->base;
		g_fpm_size = rmem->size;
	}
}

static int bcm6858_pmc_ensure_mapped(void)
{
	if (READ_ONCE(g_pmc_ready))
		return 0;

	if (!g_pmc_base) {
		g_pmc_base = ioremap(BCM6858_PHYS_PMC, BCM6858_SIZE_PMC);
		if (!g_pmc_base)
			return -ENOMEM;
	}
	if (!g_ubus4_sys)
		g_ubus4_sys = ioremap(BCM6858_PHYS_UBUS4_SYS,
				      BCM6858_SIZE_UBUS4_SYS);
	if (!g_gpio_base)
		g_gpio_base = ioremap(BCM6858_PHYS_GPIO, BCM6858_SIZE_GPIO);

	WRITE_ONCE(g_pmc_ready, true);
	return 0;
}

/*
 * Spinlock-serialized PMC v2 DQM transaction (0x80200000).
 * Drains any stale Queue 1 replies, stamps byte 2 of word 0 with an
 * incrementing msgID, writes 4 words to dqmQData[0] (+0x1c00), arms
 * gpTmr0Ctl (+0x10b4 = 0xa0061a80), and polls notEmptySts (+0x1820 BIT(1)).
 */
int bcm6858_pmc_dqm_transact(u32 w0, u32 w1, u32 w2, u32 w3, u32 reply[4])
{
	unsigned long flags;
	u32 r[4] = {};
	u8 seq, rseq, rerr;
	int drain, spins, ret = 0;

	if (!READ_ONCE(g_pmc_ready))
		return -ENODEV;

	spin_lock_irqsave(&bcm6858_pmc_lock, flags);

	/* Drain any stale reply entries from DQM queue 1 */
	for (drain = 0; drain < 16; drain++) {
		if (!(readl_relaxed(g_pmc_base + BCM6858_PMC_DQM_NOT_EMPTY_STS) &
		      BCM6858_PMC_DQM_REPLY_BIT))
			break;
		(void)readl_relaxed(g_pmc_base + BCM6858_PMC_DQM_Q1_DATA + 0x00U);
		(void)readl_relaxed(g_pmc_base + BCM6858_PMC_DQM_Q1_DATA + 0x04U);
		(void)readl_relaxed(g_pmc_base + BCM6858_PMC_DQM_Q1_DATA + 0x08U);
		(void)readl_relaxed(g_pmc_base + BCM6858_PMC_DQM_Q1_DATA + 0x0cU);
	}

	seq = g_pmc_msg_id++;
	if (!seq)
		seq = g_pmc_msg_id++;
	w0 = (w0 & ~0x00ff0000U) | ((u32)seq << 16);

	writel_relaxed(w0, g_pmc_base + BCM6858_PMC_DQM_Q0_DATA + 0x00U);
	writel_relaxed(w1, g_pmc_base + BCM6858_PMC_DQM_Q0_DATA + 0x04U);
	writel_relaxed(w2, g_pmc_base + BCM6858_PMC_DQM_Q0_DATA + 0x08U);
	writel_relaxed(w3, g_pmc_base + BCM6858_PMC_DQM_Q0_DATA + 0x0cU);
	wmb();

	/* Arm PMC gpTmr0 watchdog timer for reply timeout */
	writel_relaxed(BCM6858_PMC_GP_TMR0_TIMEOUT,
		       g_pmc_base + BCM6858_PMC_GP_TMR0_CTL);
	wmb();

	for (spins = 0; spins < 500000; spins++) {
		if (readl_relaxed(g_pmc_base + BCM6858_PMC_DQM_NOT_EMPTY_STS) &
		    BCM6858_PMC_DQM_REPLY_BIT)
			break;
		if (!(readl_relaxed(g_pmc_base + BCM6858_PMC_GP_TMR0_CTL) & BIT(31)))
			break;
		cpu_relax();
	}

	if (!(readl_relaxed(g_pmc_base + BCM6858_PMC_DQM_NOT_EMPTY_STS) &
	      BCM6858_PMC_DQM_REPLY_BIT)) {
		ret = -ETIMEDOUT;
		goto out_unlock;
	}

	r[0] = readl_relaxed(g_pmc_base + BCM6858_PMC_DQM_Q1_DATA + 0x00U);
	r[1] = readl_relaxed(g_pmc_base + BCM6858_PMC_DQM_Q1_DATA + 0x04U);
	r[2] = readl_relaxed(g_pmc_base + BCM6858_PMC_DQM_Q1_DATA + 0x08U);
	r[3] = readl_relaxed(g_pmc_base + BCM6858_PMC_DQM_Q1_DATA + 0x0cU);

	if (reply) {
		reply[0] = r[0];
		reply[1] = r[1];
		reply[2] = r[2];
		reply[3] = r[3];
	}

	rseq = (u8)((r[0] >> 16) & 0xffU);
	rerr = (u8)((r[0] >> 8) & 0xffU);
	if (rseq != seq)
		ret = -EPROTO;
	else if (rerr != 0U)
		ret = -EIO;

out_unlock:
	spin_unlock_irqrestore(&bcm6858_pmc_lock, flags);
	return ret;
}

int bcm6858_pmc_bpcm_read(u32 dev, u32 word, u32 *out)
{
	u32 reply[4] = {};
	u32 w1;
	int ret;

	if (!out)
		return -EINVAL;

	w1 = (dev & 0x3ffU) << 10;
	ret = bcm6858_pmc_dqm_transact(BCM6858_PMC_CMD_READ_BPCM, w1,
				       word, 0U, reply);
	if (!ret)
		*out = reply[2];
	return ret;
}

int bcm6858_pmc_bpcm_write(u32 dev, u32 word, u32 val)
{
	u32 w1 = (dev & 0x3ffU) << 10;

	return bcm6858_pmc_dqm_transact(BCM6858_PMC_CMD_WRITE_BPCM, w1,
					word, val, NULL);
}

int bcm6858_pmc_read_pvt(u32 sel, u32 island, s32 *adc_out)
{
	u32 reply[4] = {};
	u32 w1;
	int ret;

	if (!adc_out)
		return -EINVAL;

	w1 = (island & 0xfU) << 20;
	ret = bcm6858_pmc_dqm_transact(BCM6858_PMC_CMD_GET_PVT, w1,
				       sel, 0U, reply);
	if (!ret)
		*adc_out = (s32)reply[2];
	return ret;
}

int bcm6858_pmc_power_on_device(u32 dev_addr, u32 flags)
{
	u32 w1 = (dev_addr & 0x3ffU) << 10;
	/* Byte 3 of word 2 (BIT(24)) = restore defaults flag in PowerOnDevice */
	u32 w2 = flags ? flags : BIT(24);

	return bcm6858_pmc_dqm_transact(BCM6858_PMC_CMD_POWER_ON_DEV, w1,
					w2, 0U, NULL);
}

int bcm6858_pmc_power_on_zone(u32 dev_addr, u32 zone)
{
	u32 w1 = ((dev_addr & 0x3ffU) << 10) | (zone & 0x3ffU);

	return bcm6858_pmc_dqm_transact(BCM6858_PMC_CMD_POWER_ON_ZONE, w1,
					BIT(24), 0U, NULL);
}

static int bcm6858_pmc_pll_ch_mdiv_set(u32 pll_dev, u32 ch, u8 mdiv)
{
	u32 reg = 0x0bU + (ch >> 1);
	u32 val = 0;
	int ret;

	if (ch > 5U)
		return -EINVAL;
	ret = bcm6858_pmc_bpcm_read(pll_dev, reg, &val);
	if (ret)
		return ret;
	if (ch & 1U)
		val = (val & ~0x70ff0000U) | ((u32)mdiv << 16) | 0x80000000U;
	else
		val = (val & ~0x000070ffU) | (u32)mdiv | 0x00008000U;
	return bcm6858_pmc_bpcm_write(pll_dev, reg, val);
}

static int bcm6858_ubus4_wait_idle(void)
{
	int spins;

	for (spins = 0; spins < 500; spins++) {
		if (!(readl_relaxed(g_ubus4_sys + UBUS4_SYS_STATUS) &
		      UBUS4_SYS_STS_BUSY))
			return 0;
		udelay(1);
	}
	return -ETIMEDOUT;
}

static int bcm6858_ubus4_wait_reply(void)
{
	int spins;

	for (spins = 0; spins < 5000; spins++) {
		u32 st = readl_relaxed(g_ubus4_sys + UBUS4_SYS_STATUS);

		if (st & UBUS4_SYS_STS_RPL_VLD)
			return 0;
		udelay(1);
	}
	return -ETIMEDOUT;
}

static int bcm6858_ubus4_register_port(u32 port)
{
	int tries, ret;
	u32 cmd, rpl0 = 0, rpl1 = 0;

	/* Verified stock ubus_register_port only registers USB/SATA ports */
	if (port != 0x05U && port != 0x06U && port != 0x0eU && port != 0x0fU)
		return 0;

	if (!g_ubus4_sys)
		return -ENODEV;

	ret = bcm6858_ubus4_wait_idle();
	if (ret) {
		pr_warn("bcm6858_pmc: UBUS4 port 0x%02x busy before write (sts=0x%08x)\n",
			port, readl_relaxed(g_ubus4_sys + UBUS4_SYS_STATUS));
		return ret;
	}

	writel_relaxed(0U, g_ubus4_sys + UBUS4_SYS_CMD_DATA);
	cmd = (port << 16) | 0x01002007U;
	writel_relaxed(cmd, g_ubus4_sys + UBUS4_SYS_CMD_CTRL);
	wmb();

	ret = bcm6858_ubus4_wait_reply();
	if (ret) {
		pr_warn("bcm6858_pmc: UBUS4 port 0x%02x write reply timeout (sts=0x%08x)\n",
			port, readl_relaxed(g_ubus4_sys + UBUS4_SYS_STATUS));
		return ret;
	}
	(void)readl_relaxed(g_ubus4_sys + UBUS4_SYS_RPL_DATA0);

	cmd = (port << 16) | 0x01000007U;
	for (tries = 0; tries < 50; tries++) {
		if (bcm6858_ubus4_wait_idle())
			break;
		writel_relaxed(cmd, g_ubus4_sys + UBUS4_SYS_CMD_CTRL);
		wmb();

		if (bcm6858_ubus4_wait_reply())
			break;
		rpl0 = readl_relaxed(g_ubus4_sys + UBUS4_SYS_RPL_DATA0);
		rpl1 = readl_relaxed(g_ubus4_sys + UBUS4_SYS_RPL_DATA1);
		if (rpl1 == 2U)
			return 0;
		udelay(20);
	}

	pr_warn("bcm6858_pmc: UBUS4 port 0x%02x register timeout (sts=0x%08x rpl0=0x%08x rpl1=0x%08x)\n",
		port, readl_relaxed(g_ubus4_sys + UBUS4_SYS_STATUS), rpl0, rpl1);
	return -ETIMEDOUT;
}

u32 bcm6858_ubus4_ddr_size_bits(void)
{
	u64 ram_bytes = (u64)totalram_pages() << PAGE_SHIFT;
	u32 bits;

	if (ram_bytes < (128ULL << 20))
		ram_bytes = 512ULL << 20;
	bits = ilog2(roundup_pow_of_two(ram_bytes));
	if (bits < 27U)
		bits = 27U;
	if (bits > 31U)
		bits = 31U;
	return bits;
}
EXPORT_SYMBOL_GPL(bcm6858_ubus4_ddr_size_bits);

int bcm6858_pmc_ubus4_init(u32 master_id)
{
	const struct bcm6858_ubus4_master_cfg *cfg = NULL;
	void __iomem *mst;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(bcm6858_ubus4_masters); i++) {
		if (bcm6858_ubus4_masters[i].master_id == master_id) {
			cfg = &bcm6858_ubus4_masters[i];
			break;
		}
	}
	if (!cfg)
		return -EINVAL;

	mst = ioremap(cfg->phys, 0x1000U);
	if (!mst)
		return -ENOMEM;

	for (i = 0; i < cfg->num_credits; i++) {
		u32 off = UBUS4_MST_TOKEN_BASE +
			  (u32)cfg->credits[i].slave_id * 4U;

		writel_relaxed(cfg->credits[i].credits, mst + off);
	}

	if (cfg->has_routes) {
		for (i = 0; i < 4U; i++) {
			u32 off = UBUS4_MST_ROUTE_BASE + (0x20U + i) * 4U;

			writel_relaxed(cfg->routes[i], mst + off);
		}
	}

	writel_relaxed(0U, mst + UBUS4_MST_CONG_THRESH);

	if (cfg->remap_ddr) {
		void __iomem *win0 = mst + UBUS4_MST_DECODE_WIN0;
		void __iomem *win1 = win0 + UBUS4_MST_DECODE_WIN_STRIDE;

		/* Guarantee BIU coherency port 0x810a0000 is configured first */
		bcm6858_pmc_biu_coherency_init();
		bcm6858_pmc_detect_fpm_region();

		/* Window 0: full coherent DDR @ 0x0 via BIU port_id=2 (cache=1; 512M=29, 1G=30, 2G=31) */
		writel_relaxed(0U, win0 + 0x00U);
		writel_relaxed(0U, win0 + 0x04U);
		writel_relaxed((bcm6858_ubus4_ddr_size_bits() << 8) | 0x000a0002U,
			       win0 + 0x08U);

		/*
		 * Window 1: BCM_FPM_COHERENCY_EXCLUDE — non-coherent (cache=0)
		 * BIU port_id=2 carveout for MEMREMAP_WC FPM DDR packet pool.
		 */
		if (g_fpm_size >= SZ_1M && is_power_of_2(g_fpm_size)) {
			u32 fpm_base = (u32)(g_fpm_phys >> 8);
			u32 fpm_bits = ilog2(g_fpm_size);

			writel_relaxed(fpm_base, win1 + 0x00U);
			writel_relaxed(fpm_base, win1 + 0x04U);
			writel_relaxed((fpm_bits << 8) | 0x00020002U,
				       win1 + 0x08U);
		} else {
			writel_relaxed(0U, win1 + 0x00U);
			writel_relaxed(0U, win1 + 0x04U);
			writel_relaxed(0U, win1 + 0x08U);
		}

		/*
		 * For Runner Quads 0..3 (MST 32..35), explicitly expose PCIe0
		 * (Win2: 0xc0000000, 256 MiB, port_id=8, non-cacheable) and
		 * PCIe2 (Win3: 0xe0000000, 256 MiB, port_id=9, non-cacheable)
		 * so Quad 2 WFO engines (Cores 8/9) can issue outbound UBUS4
		 * accesses to BCM43684 BAR0/doorbells.
		 */
		if (master_id >= 32U && master_id <= 35U) {
			void __iomem *win2 = win1 + UBUS4_MST_DECODE_WIN_STRIDE;
			void __iomem *win3 = win2 + UBUS4_MST_DECODE_WIN_STRIDE;

			writel_relaxed(0x00c00000U, win2 + 0x00U);
			writel_relaxed(0x00c00000U, win2 + 0x04U);
			writel_relaxed((28U << 8) | 0x00020008U, win2 + 0x08U);
			writel_relaxed(0x00e00000U, win3 + 0x00U);
			writel_relaxed(0x00e00000U, win3 + 0x04U);
			writel_relaxed((28U << 8) | 0x00020009U, win3 + 0x08U);
		}
	}
	wmb();

	iounmap(mst);
	return 0;
}

void bcm6858_pmc_ubus4_set_fpm_exclude(phys_addr_t fpm_phys, size_t fpm_size)
{
	static const u32 xrdp_ubus_masters[] = {
		22, 23, 24, 25, 26, 32, 33, 34, 35,
	};
	unsigned int i;

	if (fpm_size < SZ_1M || !is_power_of_2(fpm_size))
		return;

	g_fpm_phys = fpm_phys;
	g_fpm_size = fpm_size;
	bcm6858_pmc_biu_coherency_init();

	for (i = 0; i < ARRAY_SIZE(xrdp_ubus_masters); i++) {
		const struct bcm6858_ubus4_master_cfg *cfg = NULL;
		void __iomem *mst;
		unsigned int j;

		for (j = 0; j < ARRAY_SIZE(bcm6858_ubus4_masters); j++) {
			if (bcm6858_ubus4_masters[j].master_id ==
			    xrdp_ubus_masters[i]) {
				cfg = &bcm6858_ubus4_masters[j];
				break;
			}
		}
		if (!cfg)
			continue;
		mst = ioremap(cfg->phys, 0x1000U);
		if (!mst)
			continue;
		writel_relaxed((u32)(fpm_phys >> 8),
			       mst + UBUS4_MST_DECODE_WIN0 + UBUS4_MST_DECODE_WIN_STRIDE + 0x00U);
		writel_relaxed((u32)(fpm_phys >> 8),
			       mst + UBUS4_MST_DECODE_WIN0 + UBUS4_MST_DECODE_WIN_STRIDE + 0x04U);
		writel_relaxed(((u32)ilog2(fpm_size) << 8) | 0x00020002U,
			       mst + UBUS4_MST_DECODE_WIN0 + UBUS4_MST_DECODE_WIN_STRIDE + 0x08U);
		wmb();
		iounmap(mst);
	}
}

/*
 * Verified pmc_lport_init sequence (CFE 0x0101ad80):
 * UNIPLL (0x0005) ch2 mdiv=5 + PowerOnDevice(0x109) + zone controls + SerDes reset.
 */
int bcm6858_pmc_lport_init(void)
{
	int ret;

	ret = bcm6858_pmc_ensure_mapped();
	if (ret)
		return ret;

	bcm6858_wdt_gpio_kick();
	ret = bcm6858_pmc_power_on_device(BCM6858_BPCM_DEV_UNIPLL, BIT(24));
	if (ret)
		return ret;
	(void)bcm6858_pmc_pll_ch_mdiv_set(BCM6858_BPCM_DEV_UNIPLL, 2U, 5U);

	ret = bcm6858_pmc_power_on_device(BCM6858_BPCM_DEV_LPORT, BIT(24));
	if (ret)
		return ret;

	ret = bcm6858_pmc_bpcm_write(BCM6858_BPCM_DEV_LPORT, 0x20U, 0x0cU);
	if (ret)
		return ret;
	ret = bcm6858_pmc_bpcm_write(BCM6858_BPCM_DEV_LPORT, 0x27U, 0x7eU);
	if (ret)
		return ret;
	ret = bcm6858_pmc_bpcm_write(BCM6858_BPCM_DEV_LPORT, 0x28U, 0x7eU);
	if (ret)
		return ret;

	/* Assert Dual SerDes 0/1 resets, wait 1 ms, then deassert */
	bcm6858_pmc_bpcm_write(BCM6858_BPCM_DEV_LPORT, 0x23U, 0x06U);
	bcm6858_pmc_bpcm_write(BCM6858_BPCM_DEV_LPORT, 0x25U, 0x06U);
	usleep_range(1000, 1500);
	bcm6858_pmc_bpcm_write(BCM6858_BPCM_DEV_LPORT, 0x23U, 0x00U);
	bcm6858_pmc_bpcm_write(BCM6858_BPCM_DEV_LPORT, 0x25U, 0x00U);
	usleep_range(1000, 1500);

	return 0;
}

/*
 * Verified pmc_xrdp_init sequence:
 * PowerOnDevice(0x10c..0x111) + BPCM reg 0x0a reset pulse + UBUS4 XRDP credits.
 */
int bcm6858_pmc_xrdp_init(void)
{
	static const u32 xrdp_devs[] = {
		BCM6858_BPCM_DEV_XRDP,
		BCM6858_BPCM_DEV_XRDP_QM,
		BCM6858_BPCM_DEV_XRDP_QUAD0,
		BCM6858_BPCM_DEV_XRDP_QUAD1,
		BCM6858_BPCM_DEV_XRDP_QUAD2,
		BCM6858_BPCM_DEV_XRDP_QUAD3,
	};
	static const u32 xrdp_ubus_masters[] = {
		22, 23, 24, 25, 26, 32, 33, 34, 35,
	};
	unsigned int i;
	u32 val;
	int ret;

	ret = bcm6858_pmc_ensure_mapped();
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(xrdp_devs); i++) {
		ret = bcm6858_pmc_power_on_device(xrdp_devs[i], BIT(24));
		if (ret)
			return ret;
	}

	/* Pulse BPCM soft-reset register 0x0a low byte: clear -> delay -> 0xff */
	for (i = 0; i < ARRAY_SIZE(xrdp_devs); i++) {
		val = 0U;
		if (!bcm6858_pmc_bpcm_read(xrdp_devs[i], 0x0aU, &val))
			bcm6858_pmc_bpcm_write(xrdp_devs[i], 0x0aU,
					       val & ~0xffU);
	}
	usleep_range(1000, 1500);
	for (i = 0; i < ARRAY_SIZE(xrdp_devs); i++) {
		val = 0U;
		if (!bcm6858_pmc_bpcm_read(xrdp_devs[i], 0x0aU, &val))
			bcm6858_pmc_bpcm_write(xrdp_devs[i], 0x0aU,
					       val | 0xffU);
	}
	usleep_range(1000, 1500);

	for (i = 0; i < ARRAY_SIZE(xrdp_ubus_masters); i++)
		bcm6858_pmc_ubus4_init(xrdp_ubus_masters[i]);

	return 0;
}

/*
 * Power on WAN block (BPCM 0x010b).
 * On BCM68580 silicon, UBUS4_SYS (0x83000000..0x830fffff) remains RAZ/WI until
 * BPCM 0x010b is powered up and unreset, so this MUST run before registering
 * UBUS4_SYS USB ports (0x0f/0x0e) or programming UBUS4_SYS masters (4/8/9).
 */
static int bcm6858_pmc_wan_init(void)
{
	u32 wan_w1 = (BCM6858_BPCM_DEV_WAN & 0x3ffU) << 10;
	int ret;

	if (READ_ONCE(g_wan_powered))
		return 0;

	ret = bcm6858_pmc_ensure_mapped();
	if (ret)
		return ret;

	bcm6858_wdt_gpio_kick();
	(void)bcm6858_pmc_dqm_transact(BCM6858_PMC_CMD_POWER_ON_DEV,
				       wan_w1, 0U, 0U, NULL);
	usleep_range(1000, 1500);
	ret = bcm6858_pmc_power_on_device(BCM6858_BPCM_DEV_WAN, BIT(24));
	if (!ret)
		ret = bcm6858_pmc_bpcm_write(BCM6858_BPCM_DEV_WAN, 0x0aU, 0U);
	if (!ret)
		WRITE_ONCE(g_wan_powered, true);
	return ret;
}

/*
 * Verified pmc_usb_power_up (stock vmlinux 0xffffffc000433d80):
 * PowerOnDevice(0x10a) + UBUS4 ports 0x0f/0x0e + master 4 credits.
 * NEVER issue PowerOffDevice(0x10a) without deregistering UBUS4 ports 0x0f/0x0e
 * first, as stock pmc_usb_power_up() never powers USB30 down before power-on.
 */
int bcm6858_pmc_usb_init(void)
{
	int ret;

	ret = bcm6858_pmc_ensure_mapped();
	if (ret)
		return ret;

	/* Ensure UBUS4_SYS (0x83000000) is awake before USB port registration */
	if (g_ubus4_sys && readl_relaxed(g_ubus4_sys) == 0U)
		(void)bcm6858_pmc_wan_init();

	bcm6858_wdt_gpio_kick();
	ret = bcm6858_pmc_power_on_device(BCM6858_BPCM_DEV_USB30, BIT(24));
	if (ret)
		return ret;
	usleep_range(1000, 1500);

	/* Stock pmc_usb_power_up() never aborts master 4 setup on port reg timeout */
	(void)bcm6858_ubus4_register_port(0x0fU);
	(void)bcm6858_ubus4_register_port(0x0eU);
	bcm6858_wdt_gpio_kick();
	return bcm6858_pmc_ubus4_init(4U);
}

/*
 * Verified pmc_pcie_power_up:
 * Core 0 -> BPCM 0x112, master 8 (dual_lane=true -> reg 0x0a: 0xff -> 0x80)
 * Core 1 -> BPCM 0x113, master 8
 * Core 2 -> BPCM 0x115, master 9 (dual_lane=false -> reg 0x0a: 0x00)
 */
int bcm6858_pmc_pcie_init(u32 core, bool dual_lane)
{
	u32 dev_addr, master_id;
	int ret;

	switch (core) {
	case 0:
		dev_addr = BCM6858_BPCM_DEV_PCIE0;
		master_id = 8U;
		break;
	case 1:
		dev_addr = BCM6858_BPCM_DEV_PCIE1;
		master_id = 8U;
		break;
	case 2:
		dev_addr = BCM6858_BPCM_DEV_PCIE2;
		master_id = 9U;
		break;
	default:
		return -EINVAL;
	}

	ret = bcm6858_pmc_ensure_mapped();
	if (ret)
		return ret;

	ret = bcm6858_pmc_power_on_zone(dev_addr, 0U);
	if (ret)
		return ret;
	msleep(10);

	if (dual_lane) {
		ret = bcm6858_pmc_bpcm_write(dev_addr, 0x0aU, 0xffU);
		if (ret)
			return ret;
		msleep(10);
		ret = bcm6858_pmc_bpcm_write(dev_addr, 0x0aU, 0x80U);
	} else {
		ret = bcm6858_pmc_bpcm_write(dev_addr, 0x0aU, 0x00U);
	}
	if (ret)
		return ret;

	return bcm6858_pmc_ubus4_init(master_id);
}

/*
 * Verified pmc_spu_power_up (Broadcom pmc_spu.c):
 * PowerOnDevice(PMB_ADDR_CRYPTO = 0x0106) + UBUS4 master 6 (0x83030000)
 * direct non-coherent MEMC credits (1, 4) for SPU-M/PDC DMA.
 */
int bcm6858_pmc_spu_init(void)
{
	int ret;

	ret = bcm6858_pmc_ensure_mapped();
	if (ret)
		return ret;

	/* Ensure UBUS4_SYS (0x83000000) is awake before programming MST_SPU (0x83030000) */
	if (g_ubus4_sys && readl_relaxed(g_ubus4_sys) == 0U)
		(void)bcm6858_pmc_wan_init();

	bcm6858_wdt_gpio_kick();
	ret = bcm6858_pmc_power_on_device(BCM6858_BPCM_DEV_SPU, BIT(24));
	if (ret)
		return ret;
	usleep_range(1000, 1500);

	return bcm6858_pmc_ubus4_init(6U);
}

int bcm6858_gpio_set_pinmux(u32 pin, u32 func)
{
	unsigned long flags;

	if (pin > 0xfffU || func > 0xfU)
		return -EINVAL;
	if (!g_gpio_base)
		return -ENODEV;

	spin_lock_irqsave(&bcm6858_gpio_lock, flags);
	writel_relaxed(0U, g_gpio_base + BCM6858_PINMUX_TEST);
	writel_relaxed((pin & 0xfffU) | ((func & 0xfU) << 12),
		       g_gpio_base + BCM6858_PINMUX_DATA);
	writel_relaxed(BCM6858_PINMUX_LOAD_CMD,
		       g_gpio_base + BCM6858_PINMUX_CTRL);
	(void)readl_relaxed(g_gpio_base + BCM6858_PINMUX_CTRL);
	spin_unlock_irqrestore(&bcm6858_gpio_lock, flags);
	return 0;
}

void bcm6858_gpio_set_output(u32 pin, bool high)
{
	unsigned long flags;
	u32 bank = pin >> 5;
	u32 bit = BIT(pin & 31U);
	u32 val;

	/*
	 * Once early init finishes, gpio-mmio owns GPIO_DIR/DATA banks 0..3
	 * with a cached shadow register (bgpio_data). Never bypass it later.
	 */
	if (!g_gpio_base || !READ_ONCE(g_gpio_early_only) || bank >= 4U)
		return;

	spin_lock_irqsave(&bcm6858_gpio_lock, flags);
	val = readl_relaxed(g_gpio_base + BCM6858_GPIO_DATA(bank));
	if (high)
		val |= bit;
	else
		val &= ~bit;
	writel_relaxed(val, g_gpio_base + BCM6858_GPIO_DATA(bank));

	val = readl_relaxed(g_gpio_base + BCM6858_GPIO_DIR(bank));
	writel_relaxed(val | bit, g_gpio_base + BCM6858_GPIO_DIR(bank));
	(void)readl_relaxed(g_gpio_base + BCM6858_GPIO_DATA(bank));
	spin_unlock_irqrestore(&bcm6858_gpio_lock, flags);
}

void bcm6858_wdt_gpio_kick(void)
{
	unsigned long flags;
	u32 bank = BCM6858_GPIO_WDT_KICK >> 5;
	u32 bit = BIT(BCM6858_GPIO_WDT_KICK & 31U);
	u32 val;

	/*
	 * After early init, gpio_wdt (running on a 2 s hard hrtimer via
	 * gpio-mmio) exclusively toggles GPIO 2; raw toggling here would
	 * desync gpio-mmio shadow state and gpio_wdt priv->state!
	 */
	if (!g_gpio_base || !READ_ONCE(g_gpio_early_only))
		return;

	spin_lock_irqsave(&bcm6858_gpio_lock, flags);
	val = readl_relaxed(g_gpio_base + BCM6858_GPIO_DATA(bank));
	val ^= bit;
	writel_relaxed(val, g_gpio_base + BCM6858_GPIO_DATA(bank));
	val = readl_relaxed(g_gpio_base + BCM6858_GPIO_DIR(bank));
	writel_relaxed(val | bit, g_gpio_base + BCM6858_GPIO_DIR(bank));
	(void)readl_relaxed(g_gpio_base + BCM6858_GPIO_DATA(bank));
	spin_unlock_irqrestore(&bcm6858_gpio_lock, flags);
}

static const struct bcm6858_pmc_ops bcm6858_pmc_core_ops = {
	.owner			= THIS_MODULE,
	.dqm_cmd		= bcm6858_pmc_dqm_transact,
	.bpcm_read		= bcm6858_pmc_bpcm_read,
	.bpcm_write		= bcm6858_pmc_bpcm_write,
	.power_on_dev		= bcm6858_pmc_power_on_device,
	.get_pvt		= bcm6858_pmc_read_pvt,
	.ubus4_init_master	= bcm6858_pmc_ubus4_init,
	.usb_power_up		= bcm6858_pmc_usb_init,
	.pcie_power_up		= bcm6858_pmc_pcie_init,
	.set_pinmux		= bcm6858_gpio_set_pinmux,
};

/*
 * Phase 1 (postcore_initcall, level 2 — BEFORE bgpio_driver at level 2s and
 * gpio_wdt at level 3/3s):
 *  1. Maps PMC/UBUS4/GPIO and registers PMC v2 DQM + UBUS4 + Pinmux ops.
 *  2. Programs ALL verified 968580XREF GPIO/LED/Button/I2C/PON pinmuxes,
 *     kicks GPIO 2 WDT once, drives GPIO 55 (10G PHY enable) HIGH, and
 *     immediately hands off GPIO_DIR/DATA exclusively to gpio-mmio so
 *     gpio_wdt probes synchronously at level 3s (~50 ms) with its 2.0 s
 *     hard hrtimer active across PMC USB/WAN power-up, NAND BBT, 432-PEB
 *     UBI attach, and all 5 USB HC probes.
 *  3. Initializes the BIU Coherency Port (0x810a0000) and detects the FPM
 *     reserved-memory carveout before any UBUS4 master is remapped to BIU.
 */
static int __init bcm6858_pmc_pinmux_early_init(void)
{
	static const u32 g3000t_gpio_func5_pins[] = {
		BCM6858_GPIO_WDT_KICK,	/* 2:  external HW watchdog */
		BCM6858_GPIO_XGPHY_EN,	/* 55: BCM84891L 10G PHY enable */
		/* 8 front-panel LEDs (active-low) */
		4U, 6U, 7U, 8U, 12U, 13U, 14U, 15U,
		/* 3 front-panel push buttons (active-low: Wi-Fi, WPS, Reset) */
		40U, 53U, 54U,
		/* PON / SFP+ control GPIOs (pin 56 is HW Rogue ONU func 2, not GPIO) */
		32U, 49U, 52U, 57U,
		/* On-board IoT radio resets (active-low): GPIO 5=BCM20703A2 BT, GPIO 18=ZGM130S Z-Wave */
		5U, 18U,
		/* 10G RJ45 port LEDs (active-high): GPIO 80=right amber, GPIO 81=left green */
		80U, 81U,
	};
	unsigned int i;
	int ret;

	if (!of_machine_is_compatible("brcm,bcm6858"))
		return 0;

	ret = bcm6858_pmc_ensure_mapped();
	if (ret) {
		pr_err("bcm6858_pmc: failed to map PMC/UBUS4/GPIO (%d)\n", ret);
		return ret;
	}

	bcm6858_register_pmc_ops(&bcm6858_pmc_core_ops);

	for (i = 0; i < ARRAY_SIZE(g3000t_gpio_func5_pins); i++)
		bcm6858_gpio_set_pinmux(g3000t_gpio_func5_pins[i],
					BCM6858_PINMUX_FUNC_GPIO);

	bcm6858_wdt_gpio_kick();
	bcm6858_gpio_set_output(BCM6858_GPIO_XGPHY_EN, true);
	/* Release active-low reset on internal BCM20703A2 USB Bluetooth controller */
	bcm6858_gpio_set_output(5U, true);
	/* Match stock Sony NSD-G3000T: M_G1 (GPIO 13, active-low) steady ON from boot */
	bcm6858_gpio_set_output(13U, false);
	/* Default 10G RJ45 LEDs OFF until eth3 links up (active-high GPIO 80/81) */
	bcm6858_gpio_set_output(80U, false);
	bcm6858_gpio_set_output(81U, false);

	/* Stock BpGetAllPinmux: HS_UART RXD/TXD (pins 16/17 func 2 -> ZGM130S Z-Wave) */
	bcm6858_gpio_set_pinmux(16U, 2U);
	bcm6858_gpio_set_pinmux(17U, 2U);

	/* I2C0 (25/26 func 1, SFP+ 0x50/0x51) & I2C1 (23/24 func 1) */
	bcm6858_gpio_set_pinmux(25U, 1U);
	bcm6858_gpio_set_pinmux(26U, 1U);
	bcm6858_gpio_set_pinmux(23U, 1U);
	bcm6858_gpio_set_pinmux(24U, 1U);

	/* Stock BpGetIfacePinmux: WAN HW Rogue ONU (pin 56 func 2) */
	bcm6858_gpio_set_pinmux(56U, 2U);

	/* Stock BpGetAllPinmux: 1G QEGPHY RJ45 hardware LEDs (LPORT_LED func 6) */
	bcm6858_gpio_set_pinmux(62U, 6U);
	bcm6858_gpio_set_pinmux(63U, 6U);
	bcm6858_gpio_set_pinmux(65U, 6U);
	bcm6858_gpio_set_pinmux(66U, 6U);
	bcm6858_gpio_set_pinmux(68U, 6U);
	bcm6858_gpio_set_pinmux(69U, 6U);

	/* Stock BpGetIfacePinmux(0x0d000000): external LPORT MDC/MDIO (pins 98/99 func 7) */
	bcm6858_gpio_set_pinmux(98U, 7U);
	bcm6858_gpio_set_pinmux(99U, 7U);

	/* Stock BpGetIfacePinmux(0x07000000): USB0/1 PWRON & PWRFLT (pins 113..116 func 1) */
	bcm6858_gpio_set_pinmux(113U, 1U);
	bcm6858_gpio_set_pinmux(114U, 1U);
	bcm6858_gpio_set_pinmux(115U, 1U);
	bcm6858_gpio_set_pinmux(116U, 1U);

	/* Hand off GPIO_DIR/DATA exclusively to gpio-mmio (level 2s) & gpio_wdt (level 3s) */
	WRITE_ONCE(g_gpio_early_only, false);

	/* Configure BIU Coherency Port (0x810a0000) & cache FPM carveout */
	bcm6858_pmc_biu_coherency_init();
	bcm6858_pmc_detect_fpm_region();

	pr_info("bcm6858_pmc: PMC v2 DQM, BIU coherency, & GPIO/LED/I2C/PON pinmux ready\n");
	return 0;
}
postcore_initcall(bcm6858_pmc_pinmux_early_init);

/*
 * Phase 2 (subsys_initcall, level 4 — AFTER gpio_wdt 2.0 s hrtimer is live):
 * Powers up DT-enabled USB, PCIe, and WAN blocks before device_initcall probes.
 */
static int __init bcm6858_pmc_early_init(void)
{
	struct device_node *np;
	int ret;

	if (!of_machine_is_compatible("brcm,bcm6858"))
		return 0;

	ret = bcm6858_pmc_ensure_mapped();
	if (ret)
		return ret;

	/*
	 * Power on WAN block (0x010b) FIRST: on BCM68580 silicon this wakes up
	 * UBUS4_SYS (0x83000000..0x830fffff), which MUST be active before USB
	 * port registration (0x0f/0x0e) and UBUS4_SYS master setup (4/8/9).
	 */
	for_each_compatible_node(np, NULL, "brcm,bcm6858-pon") {
		if (of_device_is_available(np)) {
			pr_info("bcm6858_pmc: powering WAN (0x010b)...\n");
			ret = bcm6858_pmc_wan_init();
			pr_info("bcm6858_pmc: WAN (0x010b) power-up %s (%d)\n",
				ret ? "failed" : "OK", ret);
			of_node_put(np);
			break;
		}
	}

	/* Power on USB 3.0/2.0 block if DT enables USB PHY */
	for_each_compatible_node(np, NULL, "brcm,bcm4908-usb-phy") {
		if (of_device_is_available(np)) {
			pr_info("bcm6858_pmc: powering USB30...\n");
			ret = bcm6858_pmc_usb_init();
			pr_info("bcm6858_pmc: USB30 power-up %s (%d)\n",
				ret ? "failed" : "OK", ret);
			of_node_put(np);
			break;
		}
	}

	/* Power on DT-enabled PCIe RCs (Core 0 @ 0x80040000, Core 2 @ 0x80060000) */
	for_each_compatible_node(np, NULL, "brcm,bcm6858-pcie") {
		struct resource res;
		u32 lanes = 1, core;
		bool dual;

		if (!of_device_is_available(np))
			continue;
		if (of_address_to_resource(np, 0, &res))
			continue;

		if ((res.start & 0xffff0000ULL) == 0x80040000ULL)
			core = 0;
		else if ((res.start & 0xffff0000ULL) == 0x80050000ULL)
			core = 1;
		else if ((res.start & 0xffff0000ULL) == 0x80060000ULL)
			core = 2;
		else
			continue;

		of_property_read_u32(np, "num-lanes", &lanes);
		dual = (lanes >= 2U);
		pr_info("bcm6858_pmc: powering PCIe core %u (x%u)...\n",
			core, dual ? 2U : 1U);
		ret = bcm6858_pmc_pcie_init(core, dual);
		pr_info("bcm6858_pmc: PCIe core %u (x%u) power-up %s (%d)\n",
			core, dual ? 2U : 1U, ret ? "failed" : "OK", ret);
	}

	/* Power on SPU-M Hardware Crypto Engine (BPCM 0x0106 + UBUS4 master 6) */
	for_each_compatible_node(np, NULL, "brcm,spum-crypto") {
		if (of_device_is_available(np)) {
			pr_info("bcm6858_pmc: powering SPU-M (0x0106)...\n");
			ret = bcm6858_pmc_spu_init();
			pr_info("bcm6858_pmc: SPU-M (0x0106) power-up %s (%d)\n",
				ret ? "failed" : "OK", ret);
			of_node_put(np);
			break;
		}
	}

	pr_info("bcm6858_pmc: PMC v2 DQM & UBUS4 early init complete\n");
	return 0;
}
subsys_initcall(bcm6858_pmc_early_init);
