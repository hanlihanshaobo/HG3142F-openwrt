// SPDX-License-Identifier: GPL-2.0-or-later
/* HG3142F: observe the CFE2 SRAM FIFO. Never acknowledge or consume a PD. */
#include <linux/crc32.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>

#define RNR_MEM 0x82700000
#define INST    0x10000
#define CTX     0x18000
#define FIFO    0x800
#define SLOTS   64
#define CFE_CRC 0x350fd58d

static void __iomem *rnr;
static void __iomem *regs;
static void __iomem *psram;
static bool test_frames;
module_param(test_frames, bool, 0400);
static struct proc_dir_entry *entry;

static const struct {
	u16 off;
	u32 val;
} fields[] = {
	{ 0, 0x4c }, { 0x24, 0x04000000 }, { 0x28, 18 }, { 0x2c, 0 },
	{ 0x40, 0x140 }, { 0x44, 0x800 }, { 0x80, 0xb4 },
	{ 0xa0, 0x50 }, { 0xa4, 0xdc },
};

static bool matches_cfe(void)
{
	u32 crc = ~0U;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(fields); ++i)
		if (ioread32be(rnr + CTX + fields[i].off) != fields[i].val)
			return false;
	for (i = INST; i < CTX; i += 4) {
		__be32 word = cpu_to_be32(ioread32be(rnr + i));

		crc = crc32_le(crc, (const u8 *)&word, sizeof(word));
	}
	return (crc ^ ~0U) == CFE_CRC;
}

static int fifo_show(struct seq_file *m, void *unused)
{
	unsigned int i, busy = 0, unstable = 0;

	if (!matches_cfe())
		return -ENODEV;

	seq_printf(m, "runner=%08x pc=%08x dispatcher=%08x viq=%08x\n",
		   readl(regs), readl(regs + 0x5c),
		   readl(regs + 0x80000), readl(regs + 0x80004));
	seq_printf(m, "tx=%08x:%08x:%08x:%08x dest=%08x done=%08x alloc=%08x free=%08x\n",
		   ioread32be(rnr + 0x50), ioread32be(rnr + 0x54),
		   ioread32be(rnr + 0x58), ioread32be(rnr + 0x5c),
		   ioread32be(rnr + 0xdc), ioread32be(rnr + 0x180),
		   readl(regs + 0xa1008), readl(regs + 0xa103c));
	for (i = 0; i < 4; ++i) {
		void __iomem *mac = regs + 0xa8000 + 0x1000 * i;
		void __iomem *bbh = regs + 0x98000 + 0x400 * i;

		seq_printf(m, "mac%u cmd=%08x mode=%08x bbh=%x q=%x rx=%u bytes=%u bc=%u fcs=%u\n",
			   i, readl(mac + 8), readl(mac + 0x44), readl(bbh + 0x3c),
			   readl(bbh + 4), readl(mac + 0x450), readl(mac + 0x458),
			   readl(mac + 0x468), readl(mac + 0x470));
	}
	for (i = 0; i < SLOTS; ++i) {
		void __iomem *pd = rnr + FIFO + i * 16;
		u32 w1 = ioread32be(pd + 4);
		u32 w0 = ioread32be(pd);
		u32 w2 = ioread32be(pd + 8);
		u32 w3 = ioread32be(pd + 12);

		if (w1 != ioread32be(pd + 4)) {
			++unstable;
			continue;
		}
		if (w1)
			++busy;
		if (w0 | w1 | w2 | w3)
			seq_printf(m, "pd %02u %08x %08x %08x %08x\n",
				   i, w0, w1, w2, w3);
		if (psram && i < 5 && (w0 & 0xfe003fff) == 0x80000000 &&
		    w1 == (74 + 8 * i) * 4 && (w2 & 0x81ffffff) == 0x80000000) {
			u32 bn = (w0 >> 14) & 0x7ff;
			u8 buf[128];
			unsigned int j;

			memcpy_fromio(buf, psram + bn * 128, sizeof(buf));
			if (ioread32be(pd + 4) != w1 || memcmp(buf + 60, "HG3142F_", 8))
				continue;
			seq_printf(m, "frame %u bn=%u ", i, bn);
			for (j = 18; j < 18 + (w1 >> 2); j++)
				seq_printf(m, "%02x", buf[j]);
			seq_putc(m, '\n');
		}
	}
	seq_printf(m, "cfe2 crc=%08x word1_nonzero=%u unstable=%u\n",
		   CFE_CRC, busy, unstable);
	return 0;
}

static int __init probe_init(void)
{
	if (!of_machine_is_compatible("brcm,bcm96855") ||
	    !of_machine_is_compatible("fiberhome,mb4784w"))
		return -ENODEV;
	rnr = ioremap(RNR_MEM, CTX + 0x100);
	if (!rnr)
		return -ENOMEM;
	if (!matches_cfe()) {
		iounmap(rnr);
		return -ENODEV;
	}
	regs = ioremap(0x82800000, 0xac000);
	if (!regs) {
		iounmap(rnr);
		return -ENOMEM;
	}
	if (test_frames)
		psram = ioremap(0x82000000, 2048 * 128);
	entry = proc_create_single("hg_cfe2_fifo", 0400, NULL, fifo_show);
	if (!entry) {
		if (psram)
			iounmap(psram);
		iounmap(regs);
		iounmap(rnr);
		return -ENOMEM;
	}
	return 0;
}

static void __exit probe_exit(void)
{
	proc_remove(entry);
	if (psram)
		iounmap(psram);
	iounmap(regs);
	iounmap(rnr);
}
module_init(probe_init);
module_exit(probe_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("HG3142F read-only CFE2 FIFO observer");
