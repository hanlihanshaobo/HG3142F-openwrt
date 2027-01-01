// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Broadcom BCM6856 XRDP SBPM buffer pool & BBH RX ring flush helpers.
 *
 * Preserves the exact SBPM hardware handshake, barrier ordering, bounded RDY
 * polling, and allocation rollback proven in TEWA-1108V U-Boot 2026.07.
 * All functions require priv->hw_lock held by the caller.
 */

#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/io.h>
#include <linux/minmax.h>
#include <linux/processor.h>

#include "bcm6856_xrdp.h"

#define SBPM_FAST_SPINS		200
#define SBPM_MAX_SPINS		2000

static int bcm6856_sbpm_alloc_single(struct bcm6856_xrdp_priv *priv, u32 len,
				     u32 offset, const u8 *src, u16 *bn_out)
{
	void __iomem *sbpm = bcm6856_sbpm_regs(priv);
	u32 v = 0, n;
	int i;

	if (offset >= BCM6856_SBPM_BLK_SIZE)
		return -EINVAL;

	mb();
	writel_relaxed(BCM6856_SBPM_ALLOC_CMD, sbpm + BCM6856_SBPM_ALLOC);
	wmb();

	for (i = 0; i < SBPM_MAX_SPINS; i++) {
		v = readl_relaxed(sbpm + BCM6856_SBPM_ALLOC_STAT);
		if ((v & BCM6856_SBPM_STAT_RDY) &&
		    !(v & BCM6856_SBPM_STAT_BUSY))
			break;
		if (i < SBPM_FAST_SPINS)
			cpu_relax();
		else
			udelay(1);
	}

	if (i == SBPM_MAX_SPINS || !(v & BCM6856_SBPM_STAT_ACK)) {
		priv->sbpm_stats.alloc_fail++;
		dev_err_ratelimited(priv->dev,
				    "SBPM alloc %s stat=%08x free=%08x bac=%08x isr=%08x\n",
				    i == SBPM_MAX_SPINS ? "timeout" : "NACK",
				    v,
				    readl_relaxed(sbpm + BCM6856_SBPM_FREE_STAT),
				    readl_relaxed(sbpm + BCM6856_SBPM_GL_BAC),
				    readl_relaxed(sbpm + BCM6856_SBPM_ISR));
		*bn_out = BCM6856_SBPM_NULL;
		return -EFAULT;
	}

	*bn_out = (v >> 1) & BCM6856_SBPM_BN_MASK;
	n = min_t(u32, len, BCM6856_SBPM_BLK_SIZE - offset);
	memcpy((void __force *)(priv->sbpm_buf + ((u32)*bn_out << 7) + offset),
	       src, n);
	wmb();
	priv->sbpm_stats.alloc_ok++;
	return 0;
}

int bcm6856_sbpm_free_wait(struct bcm6856_xrdp_priv *priv)
{
	void __iomem *sbpm = bcm6856_sbpm_regs(priv);
	u32 v = 0;
	u16 bn;
	int i;

	if (!priv->sbpm_free_pending)
		return 0;

	bn = priv->sbpm_free_bn;
	priv->sbpm_free_pending = false;

	for (i = 0; i < SBPM_MAX_SPINS; i++) {
		v = readl_relaxed(sbpm + BCM6856_SBPM_FREE_STAT);
		if ((v & BCM6856_SBPM_STAT_RDY) &&
		    !(v & BCM6856_SBPM_STAT_BUSY)) {
			if (v & BCM6856_SBPM_STAT_ACK) {
				priv->sbpm_stats.free_ok++;
				return 0;
			}
			priv->sbpm_stats.free_nack++;
			dev_err_ratelimited(priv->dev,
					    "SBPM free NACK bn=%04x stat=%08x\n",
					    bn, v);
			return -EFAULT;
		}
		if (i < SBPM_FAST_SPINS)
			cpu_relax();
		else
			udelay(1);
	}

	priv->sbpm_stats.free_timeout++;
	dev_err_ratelimited(priv->dev,
			    "SBPM free timeout bn=%04x stat=%08x bac=%08x isr=%08x\n",
			    bn, v,
			    readl_relaxed(sbpm + BCM6856_SBPM_GL_BAC),
			    readl_relaxed(sbpm + BCM6856_SBPM_ISR));
	return -ETIMEDOUT;
}

int bcm6856_sbpm_free_async(struct bcm6856_xrdp_priv *priv, u16 bn)
{
	void __iomem *sbpm = bcm6856_sbpm_regs(priv);

	if (bn >= BCM6856_SBPM_NULL)
		return -EINVAL;

	if (priv->sbpm_free_pending)
		bcm6856_sbpm_free_wait(priv);

	/* Ensure Normal-NC PSRAM memcpy reads complete before freeing BN */
	dma_rmb();
	writel_relaxed(BCM6856_SBPM_FREE_CMD | (bn & BCM6856_SBPM_BN_MASK),
		       sbpm + BCM6856_SBPM_FREE);
	priv->sbpm_free_bn = bn;
	priv->sbpm_free_pending = true;
	return 0;
}

int bcm6856_sbpm_free(struct bcm6856_xrdp_priv *priv, u16 bn)
{
	int ret;

	ret = bcm6856_sbpm_free_async(priv, bn);
	if (ret)
		return ret;
	return bcm6856_sbpm_free_wait(priv);
}

int bcm6856_sbpm_alloc_chain(struct bcm6856_xrdp_priv *priv, u32 len,
			     u32 offset, const u8 *src, u16 *first_out,
			     u16 *last_out, u8 *nblk_out)
{
	void __iomem *sbpm = bcm6856_sbpm_regs(priv);
	u16 first, prev, nb;
	u8 nblk = 1;
	u32 rem, chunk;
	int ret;

	if (!len || offset >= BCM6856_SBPM_BLK_SIZE)
		return -EINVAL;

	chunk = BCM6856_SBPM_BLK_SIZE - offset;
	ret = bcm6856_sbpm_alloc_single(priv, len, offset, src, &first);
	if (ret)
		return ret;

	prev = first;
	if (len <= chunk) {
		*first_out = first;
		*last_out = first;
		*nblk_out = 1;
		return 0;
	}

	rem = len - chunk;
	src += chunk;

	while (rem > 0) {
		u32 v = 0;
		int i;

		if (nblk >= BCM6856_MAX_RX_BLOCKS) {
			bcm6856_sbpm_free(priv, first);
			return -EMSGSIZE;
		}

		ret = bcm6856_sbpm_alloc_single(priv, rem, 0, src, &nb);
		if (ret) {
			bcm6856_sbpm_free(priv, first);
			return ret;
		}

		mb();
		writel_relaxed(((u32)prev & BCM6856_SBPM_BN_MASK) |
			       BCM6856_SBPM_LINK_VALID |
			       ((u32)nb << 16),
			       sbpm + BCM6856_SBPM_LINK);
		wmb();

		for (i = 0; i < SBPM_MAX_SPINS; i++) {
			v = readl_relaxed(sbpm + BCM6856_SBPM_LINK_STAT);
			if ((v & BCM6856_SBPM_STAT_RDY) &&
			    !(v & BCM6856_SBPM_STAT_BUSY))
				break;
			if (i < SBPM_FAST_SPINS)
				cpu_relax();
			else
				udelay(1);
		}

		if (i == SBPM_MAX_SPINS || !(v & BCM6856_SBPM_STAT_ACK)) {
			priv->sbpm_stats.link_fail++;
			dev_err_ratelimited(priv->dev,
					    "SBPM link %s prev=%u nb=%u stat=%08x\n",
					    i == SBPM_MAX_SPINS ? "timeout" : "NACK",
					    prev, nb, v);
			bcm6856_sbpm_free(priv, nb);
			bcm6856_sbpm_free(priv, first);
			return -EFAULT;
		}

		prev = nb;
		nblk++;
		if (rem > BCM6856_SBPM_BLK_SIZE)
			rem -= BCM6856_SBPM_BLK_SIZE;
		else
			rem = 0;
		src += BCM6856_SBPM_BLK_SIZE;
	}

	*first_out = first;
	*last_out = prev;
	*nblk_out = nblk;
	return 0;
}

static inline void bcm6856_sbpm_next_issue(struct bcm6856_xrdp_priv *priv, u16 bn)
{
	void __iomem *sbpm = bcm6856_sbpm_regs(priv);

	/* Device-nGnRE strictly orders write(NEXT) before read(NEXT_STAT) without dsb st */
	writel_relaxed(bn & BCM6856_SBPM_BN_MASK, sbpm + BCM6856_SBPM_NEXT);
}

static u16 bcm6856_sbpm_next_collect(struct bcm6856_xrdp_priv *priv)
{
	void __iomem *sbpm = bcm6856_sbpm_regs(priv);
	u32 v = 0;
	int i;

	for (i = 0; i < SBPM_MAX_SPINS; i++) {
		v = readl_relaxed(sbpm + BCM6856_SBPM_NEXT_STAT);
		if ((v & BCM6856_SBPM_STAT_RDY) &&
		    !(v & BCM6856_SBPM_STAT_BUSY))
			break;
		if (i < SBPM_FAST_SPINS)
			cpu_relax();
		else
			udelay(1);
	}

	if (i == SBPM_MAX_SPINS) {
		priv->sbpm_stats.next_timeout++;
		return BCM6856_SBPM_NULL;
	}

	/* bit0 == 1 means valid next; bit15 == 1 means end-of-chain */
	if (!(v & BCM6856_SBPM_STAT_ACK) || (v & BCM6856_SBPM_NEXT_EOC))
		return BCM6856_SBPM_NULL;

	return (v >> 1) & BCM6856_SBPM_BN_MASK;
}

/*
 * Phase B Pipelined Host RX SBPM Copy:
 *   1. Overlaps SBPM_NEXT hardware lookup of block k+1 with copying block k
 *      so SBPM_NEXT_STAT is already RDY when the copy completes (zero stall).
 *   2. Uses ARM64 Normal-NC burst memcpy() on devm_ioremap_wc() sbpm_buf
 *      instead of scalar 8B-at-a-time memcpy_fromio().
 */
int bcm6856_sbpm_copy_chain(struct bcm6856_xrdp_priv *priv, u16 first_bn,
			    u8 *dst, u32 len)
{
	const u8 __force *base = (const u8 __force *)priv->sbpm_buf;
	u16 bn = first_bn;
	u32 off, n;
	bool next_issued = false;
	int blocks;

	if (!len || len > BCM6856_MAX_FRAME || first_bn >= BCM6856_SBPM_NULL) {
		priv->sbpm_stats.copy_err++;
		return -EINVAL;
	}

	dma_rmb();
	n = min_t(u32, len, BCM6856_BBH_RX_FIRST_BYTES);
	if (len > n) {
		bcm6856_sbpm_next_issue(priv, bn);
		next_issued = true;
	}
	memcpy(dst, base + ((u32)bn << 7) + BCM6856_BBH_RX_HDR_OFF, n);
	off = n;

	for (blocks = 0; blocks < BCM6856_MAX_RX_BLOCKS && off < len; blocks++) {
		if (!next_issued)
			bcm6856_sbpm_next_issue(priv, bn);
		bn = bcm6856_sbpm_next_collect(priv);
		next_issued = false;
		if (bn == BCM6856_SBPM_NULL) {
			priv->sbpm_stats.copy_err++;
			return -EIO;
		}
		n = min_t(u32, len - off, BCM6856_SBPM_BLK_SIZE);
		if (off + n < len) {
			bcm6856_sbpm_next_issue(priv, bn);
			next_issued = true;
		}
		memcpy(dst + off, base + ((u32)bn << 7), n);
		off += n;
	}

	if (off < len) {
		priv->sbpm_stats.copy_err++;
		return -EMSGSIZE;
	}

	return 0;
}

int bcm6856_bbh_rx_flush(struct bcm6856_xrdp_priv *priv)
{
	int i, freed = 0;

	for (i = 0; i < BCM6856_BBH_RX_RING_ENTRIES; i++) {
		u32 idx = (i * 4) & 0xffU;
		void __iomem *e = priv->bbh + BCM6856_BBH_RX_RING + (idx << 2);
		u32 w0, w1, first_bn;

		w1 = bcm6856_be32_read(e + 0x04);
		if (!w1)
			continue;
		w0 = bcm6856_be32_read(e + 0x00);

		/* Explicit 32-bit MMIO clears matching verified U-Boot order */
		writel_relaxed(0, e + 0x0c);
		writel_relaxed(0, e + 0x08);
		writel_relaxed(0, e + 0x00);
		writel_relaxed(0, e + 0x04);
		wmb();

		first_bn = (w0 >> 14) & 0xffffU;
		if (first_bn < BCM6856_SBPM_NULL) {
			if (!bcm6856_sbpm_free(priv, (u16)first_bn)) {
				freed++;
				priv->sbpm_stats.rx_flush_freed++;
			}
		}
	}

	priv->rx_idx = 0;
	return freed;
}
