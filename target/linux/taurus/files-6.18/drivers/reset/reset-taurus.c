// SPDX-License-Identifier: GPL-2.0
#include <linux/err.h>
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/reset-controller.h>
#include <linux/spinlock.h>
#include <linux/types.h>

#define TAURUS_RESET_BANKS	1
#define TAURUS_RESET_BANK_SZ	32
#define TAURUS_RESET_REG_OFF	0x0
#define TAURUS_GLOBAL_BASE	0xf4320000UL
#define TAURUS_GLOBAL_SIZE	0x1000UL

struct taurus_reset_data {
	spinlock_t lock;
	struct regmap *glb;
	u32 reg_off;
	bool active_low;
	void __iomem *iobase;
	struct reset_controller_dev rcdev;
};

static int taurus_reset_update(struct reset_controller_dev *rcdev,
			       unsigned long id, bool assert)
{
	struct taurus_reset_data *data = container_of(rcdev,
						       struct taurus_reset_data,
						       rcdev);
	int bank = id / TAURUS_RESET_BANK_SZ;
	int offset = id % TAURUS_RESET_BANK_SZ;
	bool set = assert ^ data->active_low;
	unsigned long flags;
	u32 reg;
	void __iomem *addr;

	if (data->glb)
		return regmap_update_bits(data->glb, data->reg_off + bank * 4,
					  BIT(offset), set ? BIT(offset) : 0);

	addr = data->iobase + TAURUS_RESET_REG_OFF + bank * 4;
	spin_lock_irqsave(&data->lock, flags);
	reg = readl(addr);
	if (set)
		reg |= BIT(offset);
	else
		reg &= ~BIT(offset);
	writel(reg, addr);
	spin_unlock_irqrestore(&data->lock, flags);

	return 0;
}

static int taurus_reset_assert(struct reset_controller_dev *rcdev,
			       unsigned long id)
{
	return taurus_reset_update(rcdev, id, true);
}

static int taurus_reset_deassert(struct reset_controller_dev *rcdev,
				 unsigned long id)
{
	return taurus_reset_update(rcdev, id, false);
}

static int taurus_reset_status(struct reset_controller_dev *rcdev,
			       unsigned long id)
{
	struct taurus_reset_data *data = container_of(rcdev,
						       struct taurus_reset_data,
						       rcdev);
	int bank = id / TAURUS_RESET_BANK_SZ;
	int offset = id % TAURUS_RESET_BANK_SZ;
	u32 reg = 0;

	if (data->glb) {
		int ret = regmap_read(data->glb, data->reg_off + bank * 4, &reg);

		if (ret)
			return ret;
		return !!(reg & BIT(offset)) ^ data->active_low;
	}

	reg = readl(data->iobase + TAURUS_RESET_REG_OFF + bank * 4);
	return !!(reg & BIT(offset)) ^ data->active_low;
}

static const struct reset_control_ops taurus_reset_ops = {
	.assert		= taurus_reset_assert,
	.deassert	= taurus_reset_deassert,
	.status		= taurus_reset_status,
};

static int taurus_reset_probe(struct platform_device *pdev)
{
	struct taurus_reset_data *data;
	struct resource *res;

	if (!of_find_property(pdev->dev.of_node, "#reset-cells", NULL))
		return -EINVAL;

	data = devm_kzalloc(&pdev->dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return -EINVAL;

	if (res->start >= TAURUS_GLOBAL_BASE &&
	    res->start < TAURUS_GLOBAL_BASE + TAURUS_GLOBAL_SIZE) {
		struct regmap *glb;

		glb = syscon_regmap_lookup_by_compatible("realtek,taurus-soc");
		if (!IS_ERR(glb)) {
			data->glb = glb;
			data->reg_off = (u32)(res->start - TAURUS_GLOBAL_BASE);
		}
	}

	if (!data->glb) {
		data->iobase = devm_ioremap_resource(&pdev->dev, res);
		if (IS_ERR(data->iobase))
			return PTR_ERR(data->iobase);
	}

	data->active_low = of_property_read_bool(pdev->dev.of_node,
						 "realtek,active-low");
	spin_lock_init(&data->lock);

	data->rcdev.owner = THIS_MODULE;
	data->rcdev.nr_resets = TAURUS_RESET_BANKS * TAURUS_RESET_BANK_SZ;
	data->rcdev.ops = &taurus_reset_ops;
	data->rcdev.of_node = pdev->dev.of_node;
	return devm_reset_controller_register(&pdev->dev, &data->rcdev);
}

static const struct of_device_id taurus_reset_dt_ids[] = {
	{ .compatible = "realtek,taurus-reset", },
	{ /* sentinel */ },
};
MODULE_DEVICE_TABLE(of, taurus_reset_dt_ids);

static struct platform_driver taurus_reset_driver = {
	.probe	= taurus_reset_probe,
	.driver = {
		.name		= "taurus-reset",
		.of_match_table	= taurus_reset_dt_ids,
	},
};
module_platform_driver(taurus_reset_driver);

MODULE_DESCRIPTION("Realtek Taurus Reset Controller Driver");
MODULE_LICENSE("GPL");
