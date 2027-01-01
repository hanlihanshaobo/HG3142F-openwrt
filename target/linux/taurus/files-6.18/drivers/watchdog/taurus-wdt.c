// SPDX-License-Identifier: GPL-2.0
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/watchdog.h>

#define TAURUS_WDT_DEFAULT_TIMEOUT		60
#define TAURUS_WDT_DEFAULT_HIGH_RESOLUTION	0
#define TAURUS_WDT_MIN_TIMEOUT			1

static int wdt_timeout = TAURUS_WDT_DEFAULT_TIMEOUT;
static int nowayout = WATCHDOG_NOWAYOUT;
static int high_resolution = TAURUS_WDT_DEFAULT_HIGH_RESOLUTION;

module_param(wdt_timeout, int, 0);
module_param(nowayout, int, 0);
module_param(high_resolution, int, 0);

struct taurus_wdt {
	void __iomem		*regs;
	resource_size_t		regs_size;
	struct regmap		*glb;
	u32			rst_off;
	void __iomem		*rst_reg;
	struct clk		*clk;
	unsigned long		clk_rate;
	int			irq;
	u32			prescaler;
	u16			ps_div;
	u32			delay_reset;
	bool			rst;
	bool			ctrl_clksel;
	u8			delay_type;
	spinlock_t		io_lock;
	struct watchdog_device	wdt_device;
};

#define TAURUS_WDT_CTRL		0x00
#define TAURUS_WDT_PS		0x04
#define TAURUS_WDT_DIV		0x08
#define TAURUS_WDT_LD		0x0c
#define TAURUS_WDT_LOADE	0x10
#define TAURUS_WDT_CNT		0x14
#define TAURUS_WDT_IE_0		0x18
#define TAURUS_WDT_STAT_0	0x20
#define TAURUS_WDT_INT_0	0x1c
#define TAURUS_WDT_INT_1	0x28
#define TAURUS_WDT_TST		0x30

#define TAURUS_WDT_CTRL_WDTEN		BIT(0)
#define TAURUS_WDT_CTRL_RSTEN		BIT(1)
#define TAURUS_WDT_CTRL_CLKSEL		BIT(2)
#define TAURUS_WDT_CTRL_DELAY_SHIFT	12
#define TAURUS_WDT_CTRL_MAX_DELAY	0x000fffff

#define TAURUS_WDT_LOADE_WDT		BIT(0)
#define TAURUS_WDT_LOADE_PRE		BIT(1)

#define TAURUS_WDT_IE_WDTE		BIT(0)
#define TAURUS_WDT_INT_WDTI		BIT(0)

#define TAURUS_WDT_TST_DELAY_EX_SHIFT	20
#define TAURUS_WDT_TST_DELAY_EX_MASK	0xfff
#define TAURUS_WDT_TST_DELAY_EX2_SHIFT	8
#define TAURUS_WDT_TST_DELAY_EX2_MASK	0xff

#define TAURUS_WD_RESET_SUBSYS_ENABLE	BIT(4)
#define TAURUS_WD_RESET_PCIE		BIT(5)
#define TAURUS_WD_RESET_ALL_BLOCKS	BIT(6)
#define TAURUS_WD_RESET_REMAP		BIT(7)
#define TAURUS_WD_RESET_EXT_RESET	BIT(8)
#define TAURUS_WD_RESET_BITS		(TAURUS_WD_RESET_SUBSYS_ENABLE | \
					 TAURUS_WD_RESET_PCIE | \
					 TAURUS_WD_RESET_ALL_BLOCKS | \
					 TAURUS_WD_RESET_REMAP | \
					 TAURUS_WD_RESET_EXT_RESET)

static inline u32 taurus_wdt_readreg(struct taurus_wdt *wdt, u32 offset)
{
	return readl(wdt->regs + offset);
}

static inline void taurus_wdt_writereg(struct taurus_wdt *wdt, u32 offset,
				       u32 val)
{
	writel(val, wdt->regs + offset);
}

#define TAURUS_GLOBAL_BASE		0xf4320000UL
#define TAURUS_GLOBAL_SIZE		0x1000UL
#define TAURUS_GLOBAL_CONFIG_OFF	0x0c0U

static void taurus_wdt_enable_reset_routing(struct taurus_wdt *wdt)
{
	u32 val;

	if (!wdt->rst)
		return;

	if (wdt->glb) {
		regmap_update_bits(wdt->glb, wdt->rst_off,
				   TAURUS_WD_RESET_BITS, TAURUS_WD_RESET_BITS);
		return;
	}

	if (!wdt->rst_reg)
		return;

	val = readl(wdt->rst_reg);
	val |= TAURUS_WD_RESET_BITS;
	writel(val, wdt->rst_reg);
}

static int taurus_wdt_stop(struct watchdog_device *wdd)
{
	struct taurus_wdt *wdt = watchdog_get_drvdata(wdd);
	unsigned long flags;
	u32 val;

	spin_lock_irqsave(&wdt->io_lock, flags);

	val = taurus_wdt_readreg(wdt, TAURUS_WDT_CTRL);
	val &= ~TAURUS_WDT_CTRL_WDTEN;
	taurus_wdt_writereg(wdt, TAURUS_WDT_CTRL, val);

	spin_unlock_irqrestore(&wdt->io_lock, flags);

	return 0;
}

static int taurus_wdt_reload(struct watchdog_device *wdd)
{
	struct taurus_wdt *wdt = watchdog_get_drvdata(wdd);
	unsigned long flags;

	spin_lock_irqsave(&wdt->io_lock, flags);

	taurus_wdt_writereg(wdt, TAURUS_WDT_LOADE,
			    TAURUS_WDT_LOADE_WDT | TAURUS_WDT_LOADE_PRE);

	spin_unlock_irqrestore(&wdt->io_lock, flags);

	return 0;
}

static int taurus_wdt_start(struct watchdog_device *wdd)
{
	struct taurus_wdt *wdt = watchdog_get_drvdata(wdd);
	unsigned long flags;
	unsigned int data = 0;
	u32 count, ctrl;
	unsigned int clock_rate, delay_cycle;

	count = high_resolution ? wdd->timeout * 1000U : wdd->timeout;
	clock_rate = wdt->clk_rate;

	spin_lock_irqsave(&wdt->io_lock, flags);

	/* Stop counter before updating prescaler/divider/load registers. */
	ctrl = taurus_wdt_readreg(wdt, TAURUS_WDT_CTRL);
	if (ctrl & TAURUS_WDT_CTRL_WDTEN) {
		ctrl &= ~TAURUS_WDT_CTRL_WDTEN;
		taurus_wdt_writereg(wdt, TAURUS_WDT_CTRL, ctrl);
	}

	taurus_wdt_enable_reset_routing(wdt);
	taurus_wdt_writereg(wdt, TAURUS_WDT_PS, wdt->prescaler);
	taurus_wdt_writereg(wdt, TAURUS_WDT_DIV, wdt->ps_div);
	taurus_wdt_writereg(wdt, TAURUS_WDT_LD, count);
	taurus_wdt_writereg(wdt, TAURUS_WDT_LOADE,
			    TAURUS_WDT_LOADE_WDT | TAURUS_WDT_LOADE_PRE);
	taurus_wdt_writereg(wdt, TAURUS_WDT_INT_0, TAURUS_WDT_INT_WDTI);
	taurus_wdt_writereg(wdt, TAURUS_WDT_IE_0, TAURUS_WDT_IE_WDTE);

	if (wdt->rst)
		data |= TAURUS_WDT_CTRL_RSTEN;
	if (wdt->ctrl_clksel)
		data |= TAURUS_WDT_CTRL_CLKSEL;
	data |= TAURUS_WDT_CTRL_WDTEN;
	if (wdt->delay_reset) {
		unsigned int delay_ext2 = 0, tmp;

		if (wdt->delay_type == 1) {
			delay_cycle = wdt->delay_reset * (clock_rate / 1000);
			data |= (delay_cycle & TAURUS_WDT_CTRL_MAX_DELAY) <<
				TAURUS_WDT_CTRL_DELAY_SHIFT;
			if (delay_cycle >> TAURUS_WDT_TST_DELAY_EX_SHIFT)
				delay_cycle = delay_cycle >>
					      TAURUS_WDT_TST_DELAY_EX_SHIFT;
			else
				delay_cycle = 0;

			if (wdt->regs_size >= TAURUS_WDT_TST + sizeof(u32)) {
				delay_ext2 = (taurus_wdt_readreg(wdt, TAURUS_WDT_TST) >>
					      TAURUS_WDT_TST_DELAY_EX2_SHIFT) &
					     TAURUS_WDT_TST_DELAY_EX2_MASK;
				if (delay_ext2 == 0)
					delay_ext2 = 0xff;

				tmp = (delay_cycle << TAURUS_WDT_TST_DELAY_EX_SHIFT) |
				      (delay_ext2 << TAURUS_WDT_TST_DELAY_EX2_SHIFT);
				taurus_wdt_writereg(wdt, TAURUS_WDT_TST, tmp);
			}
		} else {
			delay_cycle = wdt->delay_reset * (clock_rate / 16000);
			if (delay_cycle >= TAURUS_WDT_CTRL_MAX_DELAY)
				delay_cycle = TAURUS_WDT_CTRL_MAX_DELAY;
			data |= delay_cycle << TAURUS_WDT_CTRL_DELAY_SHIFT;
		}
	}

	taurus_wdt_writereg(wdt, TAURUS_WDT_CTRL, data);

	spin_unlock_irqrestore(&wdt->io_lock, flags);

	return 0;
}

static int taurus_wdt_settimeout(struct watchdog_device *wdd, unsigned int new_time)
{
	wdd->timeout = new_time;

	if (watchdog_active(wdd) || watchdog_hw_running(wdd))
		return taurus_wdt_start(wdd);

	return 0;
}

static unsigned int taurus_wdt_gettimeleft(struct watchdog_device *wdd)
{
	struct taurus_wdt *wdt = watchdog_get_drvdata(wdd);
	unsigned long flags;
	u32 val;

	spin_lock_irqsave(&wdt->io_lock, flags);

	val = taurus_wdt_readreg(wdt, TAURUS_WDT_CNT);

	spin_unlock_irqrestore(&wdt->io_lock, flags);

	return high_resolution ? val / 1000 : val;
}

static irqreturn_t taurus_wdt_irq_handler(int irq, void *dev_id)
{
	struct platform_device *pdev = dev_id;
	struct taurus_wdt *wdt = platform_get_drvdata(pdev);
	unsigned long flags;
	u32 status;

	spin_lock_irqsave(&wdt->io_lock, flags);

	status = taurus_wdt_readreg(wdt, TAURUS_WDT_INT_0);
	if (!(status & TAURUS_WDT_INT_WDTI)) {
		spin_unlock_irqrestore(&wdt->io_lock, flags);
		return IRQ_NONE;
	}

	taurus_wdt_writereg(wdt, TAURUS_WDT_INT_0, TAURUS_WDT_INT_WDTI);
	taurus_wdt_writereg(wdt, TAURUS_WDT_IE_0, 0);

	spin_unlock_irqrestore(&wdt->io_lock, flags);

	if (wdt->rst)
		dev_emerg(&pdev->dev,
			  "watchdog timed out, waiting for hardware reset\n");
	else
		dev_info(&pdev->dev,
			 "watchdog timed out, internal reset not enabled\n");

	return IRQ_HANDLED;
}

static const struct watchdog_info taurus_wdt_info = {
	.identity	= "taurus watchdog",
	.options	= WDIOF_SETTIMEOUT | WDIOF_KEEPALIVEPING |
			  WDIOF_MAGICCLOSE,
};

static const struct watchdog_ops taurus_wdt_ops = {
	.owner = THIS_MODULE,
	.start = taurus_wdt_start,
	.stop = taurus_wdt_stop,
	.ping = taurus_wdt_reload,
	.set_timeout = taurus_wdt_settimeout,
	.get_timeleft = taurus_wdt_gettimeleft,
};

static int taurus_wdt_probe(struct platform_device *pdev)
{
	struct resource *res;
	int ret, irq;
	unsigned long clock_f;
	struct taurus_wdt *wdt;
	struct watchdog_device *wdt_device;

	wdt = devm_kzalloc(&pdev->dev, sizeof(*wdt), GFP_KERNEL);
	if (!wdt)
		return -ENOMEM;

	wdt_device = &wdt->wdt_device;
	wdt_device->info = &taurus_wdt_info;
	wdt_device->ops = &taurus_wdt_ops;
	wdt_device->timeout = TAURUS_WDT_DEFAULT_TIMEOUT;
	wdt_device->min_timeout = TAURUS_WDT_MIN_TIMEOUT;
	if (high_resolution)
		wdt_device->max_timeout = U32_MAX / 1000;
	else
		wdt_device->max_timeout = U32_MAX;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return -EINVAL;
	wdt->regs_size = resource_size(res);
	wdt->regs = devm_ioremap(&pdev->dev, res->start, wdt->regs_size);
	if (!wdt->regs)
		return -ENOMEM;

	ret = of_property_read_u32(pdev->dev.of_node, "delay-reset",
				   &wdt->delay_reset);
	if (ret != 0)
		wdt->delay_reset = 0;

	ret = of_property_read_u8(pdev->dev.of_node, "delay-type",
				  &wdt->delay_type);
	if (ret != 0)
		wdt->delay_type = 0;

	wdt->rst = of_property_read_bool(pdev->dev.of_node, "reset-on-timeout");

	if (wdt->rst) {
		res = platform_get_resource(pdev, IORESOURCE_MEM, 1);
		if (!res)
			return -EINVAL;
		if (res->start >= TAURUS_GLOBAL_BASE &&
		    res->start < TAURUS_GLOBAL_BASE + TAURUS_GLOBAL_SIZE) {
			struct regmap *glb;

			glb = syscon_regmap_lookup_by_compatible("realtek,taurus-soc");
			if (!IS_ERR(glb)) {
				wdt->glb = glb;
				wdt->rst_off = (u32)(res->start - TAURUS_GLOBAL_BASE);
			}
		}
		if (!wdt->glb) {
			wdt->rst_reg = devm_ioremap(&pdev->dev, res->start,
						    resource_size(res));
			if (!wdt->rst_reg)
				return -ENOMEM;
		}

		taurus_wdt_enable_reset_routing(wdt);
	}

	res = platform_get_resource(pdev, IORESOURCE_MEM, 3);
	if (res) {
		void __iomem *tmp_reg;

		tmp_reg = devm_ioremap(&pdev->dev, res->start, resource_size(res));
		if (!tmp_reg)
			return -ENOMEM;

		writel(0x1, tmp_reg);
		devm_iounmap(&pdev->dev, tmp_reg);
	}

	wdt_device->parent = &pdev->dev;

	ret = watchdog_init_timeout(wdt_device, wdt_timeout, &pdev->dev);
	if (ret)
		return ret;

	watchdog_set_nowayout(wdt_device, nowayout);
	watchdog_set_drvdata(wdt_device, wdt);

	wdt->clk = devm_clk_get_enabled(&pdev->dev, NULL);
	if (IS_ERR(wdt->clk))
		return PTR_ERR(wdt->clk);

	clock_f = clk_get_rate(wdt->clk);
	wdt->clk_rate = clock_f;
	wdt->prescaler = clock_f / 1000 - 1;
	if (high_resolution) {
		wdt->ps_div = 0;
		wdt->ctrl_clksel = 1;
	} else {
		wdt->ps_div = 1000;
		wdt->ctrl_clksel = 0;
	}

	spin_lock_init(&wdt->io_lock);
	platform_set_drvdata(pdev, wdt);

	irq = platform_get_irq_optional(pdev, 0);
	wdt->irq = irq;
	if (irq >= 0) {
		ret = devm_request_irq(&pdev->dev, irq, taurus_wdt_irq_handler,
				       0, pdev->name, pdev);
		if (ret) {
			dev_err(&pdev->dev,
				"cannot register interrupt handler err=%d\n",
				ret);
			return ret;
		}
	}

	if (taurus_wdt_readreg(wdt, TAURUS_WDT_CTRL) & TAURUS_WDT_CTRL_WDTEN) {
		taurus_wdt_start(wdt_device);
		set_bit(WDOG_HW_RUNNING, &wdt_device->status);
	}

	ret = watchdog_register_device(wdt_device);
	if (ret)
		return ret;

	return 0;
}

static void taurus_wdt_remove(struct platform_device *pdev)
{
	struct taurus_wdt *wdt = platform_get_drvdata(pdev);
	unsigned long flags;

	taurus_wdt_stop(&wdt->wdt_device);
	spin_lock_irqsave(&wdt->io_lock, flags);
	taurus_wdt_writereg(wdt, TAURUS_WDT_IE_0, 0);
	spin_unlock_irqrestore(&wdt->io_lock, flags);
	if (wdt->irq >= 0)
		devm_free_irq(&pdev->dev, wdt->irq, pdev);
	watchdog_unregister_device(&wdt->wdt_device);
}

static int __maybe_unused taurus_wdt_suspend(struct device *dev)
{
	struct taurus_wdt *wdt = dev_get_drvdata(dev);

	taurus_wdt_stop(&wdt->wdt_device);
	clk_disable_unprepare(wdt->clk);

	return 0;
}

static int __maybe_unused taurus_wdt_resume(struct device *dev)
{
	struct taurus_wdt *wdt = dev_get_drvdata(dev);
	int ret;

	ret = clk_prepare_enable(wdt->clk);
	if (ret)
		return ret;
	taurus_wdt_start(&wdt->wdt_device);

	return 0;
}

static SIMPLE_DEV_PM_OPS(taurus_wdt_pm_ops, taurus_wdt_suspend,
			 taurus_wdt_resume);

static const struct of_device_id taurus_wdt_of_match[] = {
	{ .compatible = "realtek,taurus-wdt", },
	{ }
};
MODULE_DEVICE_TABLE(of, taurus_wdt_of_match);

static struct platform_driver taurus_wdt_driver = {
	.probe = taurus_wdt_probe,
	.remove = taurus_wdt_remove,
	.driver = {
		.name = "taurus-wdt",
		.of_match_table = taurus_wdt_of_match,
		.pm = &taurus_wdt_pm_ops,
	},
};
module_platform_driver(taurus_wdt_driver);

MODULE_DESCRIPTION("Realtek Taurus peripheral watchdog driver");
MODULE_LICENSE("GPL");
