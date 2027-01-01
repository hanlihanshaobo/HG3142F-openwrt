// SPDX-License-Identifier: GPL-2.0
/*
 * Realtek Taurus (RTL9617C) hardware crypto accelerator driver
 *
 * Supports AES-CBC (128/192/256-bit keys) and AES-GCM / RFC4106(AES-GCM)
 * using the IPsec DMA engine at 0x90500000, with:
 *   - Zero-copy scatter-gather DMA (dma_map_sg) with automatic bounce fallback
 *   - Runtime clock scaling (div_crypto_clk) guarded by NIST CBC/GCM KAT
 *   - Hardware key-slot discovery probe
 *   - Exclusive PE0/PE1 handover API (rtk_crypto_pe_acquire/release) with
 *     seamless ARMv8-CE fallback while PE owns the engine
 */

#include <crypto/aead.h>
#include <crypto/aes.h>
#include <crypto/algapi.h>
#include <crypto/gcm.h>
#include <crypto/internal/aead.h>
#include <crypto/internal/skcipher.h>
#include <crypto/scatterwalk.h>
#include <crypto/skcipher.h>
#include <linux/atomic.h>
#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/scatterlist.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/soc/realtek/rtl9617c-crypto.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#define RTK_CRYPTO_DRV_NAME		"rtk-taurus-crypto"

/* Register offsets */
#define RTK_REG_SRC_WORD0		0x004
#define RTK_REG_SRC_ADDR		0x008
#define RTK_REG_CTRL_STAT		0x010
#define RTK_REG_IRQ_CTRL		0x014
#define RTK_REG_DMA_BURST		0x018
#define RTK_REG_ERR_STAT		0x01c
#define RTK_REG_MODE_CTRL		0x030
#define RTK_REG_KEY_SLOT(s)		(0x500 + (s) * 32)
#define RTK_REG_REV			0x888
#define RTK_REG_DST_WORD0		0x1004
#define RTK_REG_DST_ADDR		0x1008

/* Protect control register bit enabling crypto MMIO/DMA */
#define RTK_PROTECT_CRYPTO_EN		BIT(4)

/* CTRL_STAT bits */
#define RTK_STAT_SRST			(BIT(31) | BIT(0))
#define RTK_STAT_DONE			BIT(4)
#define RTK_STAT_CNT_MODE		BIT(7)

/* IRQ_CTRL mask values (active-low enable: 0 = unmasked, 0xffff = masked) */
#define RTK_IRQ_UNMASK_ALL		0x00000000U
#define RTK_IRQ_MASK_BIT0		0x00000001U
#define RTK_IRQ_MASK_ALL		0x0000ffffU

/* Mode & DMA defaults */
#define RTK_MODE_CTRL_DEFAULT		0x0000061eU
#define RTK_DMA_BURST_DEFAULT		0x01010000U

/* Descriptor word0 encodings */
#define RTK_SRC_LAST			BIT(28)
#define RTK_SRC_MORE			0x40000000U
#define RTK_SRC_END			0x50000000U
#define RTK_SRC_CMD_INLINE		0x63000000U
#define RTK_SRC_KEY_INLINE		0x60000000U
#define RTK_SRC_CMD_SLOT_BASE		0x67008000U
#define RTK_SRC_IV_SLOT_BASE		0x64008000U

#define RTK_DST_MORE			0x68000000U
#define RTK_DST_END			0x78000000U
#define RTK_DST_ICV_MORE		0x40000000U
#define RTK_DST_ICV_END			0x50000000U

/* Command word0 templates (bits [9:8] select AES key size: 0=128,1=192,2=256) */
#define RTK_CMD0_AES_CBC_DEC		0x40000001U
#define RTK_CMD0_AES_CBC_ENC		0x40000081U
#define RTK_CMD0_AES_GCM_DEC		0x40000008U
#define RTK_CMD0_AES_GCM_ENC		0x40000088U

/* Hardware descriptor limits */
#define RTK_MAX_HW_SEG			16368U
#define RTK_MAX_HW_TOTAL		SZ_64K
#define RTK_MAX_HW_AAD			31U
#define RTK_MAX_SG_NENTS		16U
#define RTK_MAX_SG_FRAGS		8U
#define RTK_MAX_KEY_SLOT_PROBE		16U
#define RTK_QUEUE_LEN			256
#define RTK_TIMEOUT_MS			500
#define RTK_DMA_BUF_SZ			SZ_64K
#define RTK_CLK_MIN_MHZ			50U
#define RTK_CLK_MAX_MHZ			400U
#define RTK_MIN_HW_BYTES_DEFAULT	4096U
#define RTK_MAX_HW_QUEUE_DEFAULT	2U
#define RTK_MAX_HW_QUEUE_CAP		32U
#define RTK_BENCH_SIZES			4U

/* Sub-offsets inside coherent DMA pool */
#define RTK_OFF_CMD			0x0000
#define RTK_OFF_KEY			0x0040
#define RTK_OFF_IV			0x0080
#define RTK_OFF_AAD			0x00c0
#define RTK_OFF_ICV			0x0100
#define RTK_OFF_ZERO			0x0140
#define RTK_OFF_SRC			0x1000
#define RTK_OFF_DST			0x6000
#define RTK_BOUNCE_MAX			(RTK_OFF_DST - RTK_OFF_SRC)

enum rtk_crypto_mode {
	RTK_CRYPTO_MODE_CPU = 0,	/* Always route to ARMv8-CE fallback */
	RTK_CRYPTO_MODE_HYBRID = 1,	/* >=min_hw_bytes to HW; overflow to ARMv8-CE */
	RTK_CRYPTO_MODE_HW = 2,		/* All HW-capable requests to HW */
};

static int prio = 350;
module_param(prio, int, 0444);
MODULE_PARM_DESC(prio, "Crypto algorithm registration priority (default 350 > ARMv8-CE 300)");

static bool use_irq = true;

static bool zero_copy = false;
module_param(zero_copy, bool, 0644);
MODULE_PARM_DESC(zero_copy, "Use zero-copy dma_map_sg scatter-gather DMA (default false; bounce avoids unaligned kTLS sk_msg cache-line invalidation)");

struct rtk_crypto_dev;

/* Singleton pointer for PE handover API (guarded by rtk_crypto_global_lock) */
static DEFINE_MUTEX(rtk_crypto_global_lock);
static struct rtk_crypto_dev *rtk_crypto_gdev;

struct rtk_dma_seg {
	dma_addr_t addr;
	unsigned int len;
};

struct rtk_bench_row {
	unsigned int size;
	u32 hw_poll_kbps;
	u32 hw_irq_kbps;
	u32 cpu_ce_kbps;
	bool verified;
};

struct rtk_skcipher_alg {
	struct skcipher_alg alg;
	struct rtk_crypto_dev *rdev;
};

struct rtk_aead_alg {
	struct aead_alg alg;
	struct rtk_crypto_dev *rdev;
	bool is_rfc4106;
};

struct rtk_cipher_ctx {
	struct rtk_crypto_dev *rdev;
	struct crypto_skcipher *fallback;
	u8 key[AES_MAX_KEY_SIZE];
	unsigned int keylen;
};

struct rtk_aead_ctx {
	struct rtk_crypto_dev *rdev;
	struct crypto_aead *fallback;
	u8 key[AES_MAX_KEY_SIZE];
	u8 salt[4];
	unsigned int keylen;
	unsigned int authsize;
	bool is_rfc4106;
};

struct rtk_skcipher_reqctx {
	bool enc;
	/* Must be last for fallback skcipher request context */
	struct skcipher_request fb_req;
};

struct rtk_aead_reqctx {
	bool enc;
	/* Must be last for fallback AEAD request context */
	struct aead_request fb_req;
};

struct rtk_crypto_dev {
	struct device *dev;
	void __iomem *base;
	void __iomem *protect;
	struct clk *clk;
	struct dentry *debugfs;
	int irq;
	u32 rev;
	unsigned int hw_key_slots;

	struct mutex hw_lock;	/* serializes clock scaling, KAT, bench & PE handover */
	bool pe_owned;
	bool ready;
	bool last_kat_ok;
	u32 last_kat_us;

	unsigned int offload_mode;
	unsigned int min_hw_bytes;
	unsigned int max_hw_queue;
	atomic_t inflight;

	spinlock_t q_lock;	/* protects queue */
	struct crypto_queue queue;
	struct workqueue_struct *wq;
	struct work_struct work;

	struct completion done;
	u32 irq_err;

	atomic64_t ops_cbc;
	atomic64_t ops_gcm;
	atomic64_t ops_sg;
	atomic64_t ops_bounce;
	atomic64_t ops_pe_fallback;
	atomic64_t ops_small_cpu;
	atomic64_t ops_overflow_cpu;
	atomic64_t ops_cpu_bypass;

	bool bench_valid;
	bool bench_tls13_ok;
	unsigned long bench_clk_mhz;
	struct rtk_bench_row bench[RTK_BENCH_SIZES];

	void *dma_cpu;
	dma_addr_t dma_bus;
	u32 *cmd;
	dma_addr_t cmd_dma;
	u8 *key;
	dma_addr_t key_dma;
	u8 *iv;
	dma_addr_t iv_dma;
	u8 *aad;
	dma_addr_t aad_dma;
	u8 *icv;
	dma_addr_t icv_dma;
	u8 *zero;
	dma_addr_t zero_dma;
	u8 *src;
	dma_addr_t src_dma;
	u8 *dst;
	dma_addr_t dst_dma;

	u8 active_key[AES_MAX_KEY_SIZE];
	unsigned int active_keylen;

	struct rtk_skcipher_alg skcipher;
	struct rtk_aead_alg aead[2];
};

static inline void rtk_push_src(struct rtk_crypto_dev *rdev, u32 word0,
				dma_addr_t addr)
{
	wmb(); /* Ensure descriptor payload reaches DMA RAM before MMIO kick */
	writel(word0, rdev->base + RTK_REG_SRC_WORD0);
	writel(lower_32_bits(addr), rdev->base + RTK_REG_SRC_ADDR);
}

static inline void rtk_push_dst(struct rtk_crypto_dev *rdev, u32 word0,
				dma_addr_t addr)
{
	wmb(); /* Ensure DST descriptor is ordered before SRC kick */
	writel(word0, rdev->base + RTK_REG_DST_WORD0);
	writel(lower_32_bits(addr), rdev->base + RTK_REG_DST_ADDR);
}

static void rtk_hw_init_mode(struct rtk_crypto_dev *rdev, bool unmask_irq)
{
	u32 val;

	if (rdev->protect) {
		val = readl(rdev->protect);
		writel(val | RTK_PROTECT_CRYPTO_EN, rdev->protect);
	}

	val = readl(rdev->base + RTK_REG_CTRL_STAT);
	writel(val | RTK_STAT_SRST, rdev->base + RTK_REG_CTRL_STAT);
	udelay(10);

	val = readl(rdev->base + RTK_REG_CTRL_STAT);
	val &= ~RTK_STAT_CNT_MODE;
	writel(val, rdev->base + RTK_REG_CTRL_STAT);

	val = readl(rdev->base + RTK_REG_MODE_CTRL);
	writel(val | RTK_MODE_CTRL_DEFAULT, rdev->base + RTK_REG_MODE_CTRL);

	val = readl(rdev->base + RTK_REG_DMA_BURST);
	writel(val | RTK_DMA_BURST_DEFAULT, rdev->base + RTK_REG_DMA_BURST);

	writel(RTK_IRQ_MASK_ALL, rdev->base + RTK_REG_ERR_STAT);
	writel(RTK_STAT_DONE, rdev->base + RTK_REG_CTRL_STAT);
	writel(unmask_irq && READ_ONCE(use_irq) && rdev->irq > 0 ?
	       RTK_IRQ_UNMASK_ALL : RTK_IRQ_MASK_ALL,
	       rdev->base + RTK_REG_IRQ_CTRL);

	memzero_explicit(rdev->active_key, sizeof(rdev->active_key));
	rdev->active_keylen = 0;
}

static void rtk_hw_init(struct rtk_crypto_dev *rdev)
{
	rtk_hw_init_mode(rdev, !READ_ONCE(rdev->pe_owned));
}

/* Safely probe contiguous writable 32B HW key slots (0x500 + s*0x20). */
static unsigned int rtk_probe_key_slots(struct rtk_crypto_dev *rdev)
{
	unsigned int s, count = 0;

	for (s = 0; s < RTK_MAX_KEY_SLOT_PROBE; s++) {
		u32 pat = 0xa5005a00U ^ (s * 0x01010101U);
		u32 rd;

		writel(pat, rdev->base + RTK_REG_KEY_SLOT(s));
		rd = readl(rdev->base + RTK_REG_KEY_SLOT(s));
		writel(0, rdev->base + RTK_REG_KEY_SLOT(s));
		if (rd != pat)
			break;
		count++;
	}
	return count;
}

static irqreturn_t rtk_crypto_isr(int irq, void *data)
{
	struct rtk_crypto_dev *rdev = data;
	u32 stat, err;

	stat = readl(rdev->base + RTK_REG_CTRL_STAT);
	err = readl(rdev->base + RTK_REG_ERR_STAT);
	if (!(stat & RTK_STAT_DONE) && !err)
		return IRQ_NONE;

	writel(RTK_IRQ_MASK_BIT0, rdev->base + RTK_REG_IRQ_CTRL);
	if (stat & RTK_STAT_DONE)
		writel(RTK_STAT_DONE, rdev->base + RTK_REG_CTRL_STAT);
	if (err) {
		rdev->irq_err = err;
		writel(err, rdev->base + RTK_REG_ERR_STAT);
	} else {
		rdev->irq_err = 0;
	}

	writel(READ_ONCE(use_irq) && !READ_ONCE(rdev->pe_owned) ?
	       RTK_IRQ_UNMASK_ALL : RTK_IRQ_MASK_ALL,
	       rdev->base + RTK_REG_IRQ_CTRL);
	complete(&rdev->done);
	return IRQ_HANDLED;
}

static int rtk_crypto_set_use_irq_locked(struct rtk_crypto_dev *rdev,
					 bool enable)
{
	if (rdev->pe_owned)
		return -EBUSY;

	WRITE_ONCE(use_irq, enable);
	if (!enable && rdev->irq > 0) {
		writel(RTK_IRQ_MASK_ALL, rdev->base + RTK_REG_IRQ_CTRL);
		synchronize_irq(rdev->irq);
	}
	rtk_hw_init(rdev);
	return 0;
}

static int rtk_use_irq_set(const char *val, const struct kernel_param *kp)
{
	struct rtk_crypto_dev *rdev;
	bool enable;
	int ret;

	ret = kstrtobool(val, &enable);
	if (ret)
		return ret;

	mutex_lock(&rtk_crypto_global_lock);
	rdev = rtk_crypto_gdev;
	if (!rdev) {
		WRITE_ONCE(use_irq, enable);
		mutex_unlock(&rtk_crypto_global_lock);
		return 0;
	}

	flush_work(&rdev->work);
	mutex_lock(&rdev->hw_lock);
	ret = rtk_crypto_set_use_irq_locked(rdev, enable);
	mutex_unlock(&rdev->hw_lock);
	mutex_unlock(&rtk_crypto_global_lock);
	return ret;
}

static const struct kernel_param_ops rtk_use_irq_ops = {
	.set = rtk_use_irq_set,
	.get = param_get_bool,
};
module_param_cb(use_irq, &rtk_use_irq_ops, &use_irq, 0644);
MODULE_PARM_DESC(use_irq, "Use SPI interrupt completion instead of polling (default true)");

static int rtk_wait_done(struct rtk_crypto_dev *rdev)
{
	int loops = 500000;
	u32 stat, err;

	if (READ_ONCE(use_irq) && rdev->irq > 0) {
		if (!wait_for_completion_timeout(&rdev->done,
						 msecs_to_jiffies(RTK_TIMEOUT_MS))) {
			dev_err_ratelimited(rdev->dev,
					    "crypto timeout stat=0x%08x err=0x%08x\n",
					    readl(rdev->base + RTK_REG_CTRL_STAT),
					    readl(rdev->base + RTK_REG_ERR_STAT));
			disable_irq(rdev->irq);
			rtk_hw_init(rdev);
			enable_irq(rdev->irq);
			return -ETIMEDOUT;
		}
		if (rdev->irq_err) {
			dev_err_ratelimited(rdev->dev,
					    "crypto irq err=0x%08x\n",
					    rdev->irq_err);
			disable_irq(rdev->irq);
			rtk_hw_init(rdev);
			enable_irq(rdev->irq);
			return -EIO;
		}
		return 0;
	}

	while (loops--) {
		err = readl(rdev->base + RTK_REG_ERR_STAT);
		if (unlikely(err)) {
			writel(err, rdev->base + RTK_REG_ERR_STAT);
			rtk_hw_init(rdev);
			return -EIO;
		}
		stat = readl(rdev->base + RTK_REG_CTRL_STAT);
		if (likely(stat & RTK_STAT_DONE)) {
			writel(RTK_STAT_DONE, rdev->base + RTK_REG_CTRL_STAT);
			return 0;
		}
		cpu_relax();
	}

	rtk_hw_init(rdev);
	return -ETIMEDOUT;
}

static u32 rtk_aes_kl_bits(unsigned int keylen)
{
	if (keylen == AES_KEYSIZE_256)
		return 2;
	if (keylen == AES_KEYSIZE_192)
		return 1;
	return 0;
}

static void rtk_write_hw_key(struct rtk_crypto_dev *rdev, const u8 *key,
			     unsigned int keylen)
{
	u32 words[8] = { };
	int i;

	if (rdev->active_keylen == keylen &&
	    !crypto_memneq(rdev->active_key, key, keylen))
		return;

	memcpy(words, key, min_t(unsigned int, keylen, AES_MAX_KEY_SIZE));
	for (i = 0; i < ARRAY_SIZE(words); i++)
		writel(cpu_to_be32(words[i]),
		       rdev->base + RTK_REG_KEY_SLOT(0) + i * 4);
	memzero_explicit(words, sizeof(words));

	memcpy(rdev->active_key, key, keylen);
	rdev->active_keylen = keylen;
}

static int rtk_hw_aes_cbc_segs(struct rtk_crypto_dev *rdev, bool enc,
			       const u8 *key, unsigned int keylen,
			       const u8 *iv, unsigned int total_len,
			       const struct rtk_dma_seg *src_segs,
			       unsigned int nsrc,
			       const struct rtk_dma_seg *dst_segs,
			       unsigned int ndst)
{
	u32 kl = rtk_aes_kl_bits(keylen);
	unsigned int i;
	int ret;

	memset(rdev->cmd, 0, 28);
	rdev->cmd[0] = (enc ? RTK_CMD0_AES_CBC_ENC : RTK_CMD0_AES_CBC_DEC) |
		       (kl << 8);
	rdev->cmd[1] = 0x00020000U | ((total_len & 0xf) << 4);
	rdev->cmd[2] = ((total_len + 15) >> 4) << 16;

	memcpy(rdev->key, key, keylen);
	memcpy(rdev->iv, iv, AES_BLOCK_SIZE);

	if (READ_ONCE(use_irq) && rdev->irq > 0)
		reinit_completion(&rdev->done);

	for (i = 0; i < ndst; i++) {
		u32 w0 = ((i + 1 == ndst) ? RTK_DST_END : RTK_DST_MORE) |
			 (dst_segs[i].len & 0xffffffU);
		rtk_push_dst(rdev, w0, dst_segs[i].addr);
	}

	rtk_push_src(rdev, RTK_SRC_CMD_INLINE, rdev->cmd_dma);
	rtk_push_src(rdev, RTK_SRC_KEY_INLINE | ((keylen / 4) & 0xf),
		     rdev->key_dma);
	rtk_push_src(rdev, RTK_SRC_KEY_INLINE | ((AES_BLOCK_SIZE / 4) << 4),
		     rdev->iv_dma);

	for (i = 0; i < nsrc; i++) {
		u32 w0 = ((i + 1 == nsrc) ? RTK_SRC_END : RTK_SRC_MORE) |
			 ((src_segs[i].len & 0x3fffU) << 14);
		rtk_push_src(rdev, w0, src_segs[i].addr);
	}

	ret = rtk_wait_done(rdev);
	if (!ret)
		rmb(); /* Order DMA completion before reading output buffer */

	return ret;
}

static int rtk_hw_aes_cbc(struct rtk_crypto_dev *rdev, bool enc,
			  const u8 *key, unsigned int keylen,
			  const u8 *iv, unsigned int len)
{
	struct rtk_dma_seg s = { .addr = rdev->src_dma, .len = len };
	struct rtk_dma_seg d = { .addr = rdev->dst_dma, .len = len };

	return rtk_hw_aes_cbc_segs(rdev, enc, key, keylen, iv, len, &s, 1, &d, 1);
}

static int rtk_hw_aes_gcm_segs(struct rtk_crypto_dev *rdev, bool enc,
			       const u8 *key, unsigned int keylen,
			       const u8 *iv12, unsigned int aad_len,
			       unsigned int pt_len,
			       const struct rtk_dma_seg *src_segs,
			       unsigned int nsrc,
			       const struct rtk_dma_seg *dst_segs,
			       unsigned int ndst)
{
	u32 kl = rtk_aes_kl_bits(keylen);
	unsigned int aad_pad = (16 - (aad_len & 0xf)) & 0xf;
	unsigned int data_pad = (16 - (pt_len & 0xf)) & 0xf;
	unsigned int i;
	int ret;

	rtk_write_hw_key(rdev, key, keylen);

	memset(rdev->cmd, 0, 28);
	rdev->cmd[0] = (enc ? RTK_CMD0_AES_GCM_ENC : RTK_CMD0_AES_GCM_DEC) |
		       (kl << 8);
	rdev->cmd[1] = 0x00020000U | ((pt_len & 0xf) << 4) | (aad_len & 0xf);
	rdev->cmd[2] = ((((aad_len + 15) >> 4) & 0x3f) << 8) |
		       (((pt_len + 15) >> 4) << 16);

	memcpy(rdev->iv, iv12, GCM_AES_IV_SIZE);
	*(__be32 *)(rdev->iv + GCM_AES_IV_SIZE) = cpu_to_be32(1);

	if (READ_ONCE(use_irq) && rdev->irq > 0)
		reinit_completion(&rdev->done);

	/*
	 * Output plaintext/ciphertext to DMA dst segments and the computed
	 * 16-byte GHASH tag to DMA icv; decrypt verifies the tag safely in CPU.
	 */
	for (i = 0; i < ndst; i++)
		rtk_push_dst(rdev, RTK_DST_MORE | (dst_segs[i].len & 0xffffffU),
			     dst_segs[i].addr);
	rtk_push_dst(rdev, RTK_DST_ICV_END | AES_BLOCK_SIZE, rdev->icv_dma);

	rtk_push_src(rdev, RTK_SRC_CMD_SLOT_BASE, rdev->cmd_dma);
	rtk_push_src(rdev, RTK_SRC_IV_SLOT_BASE | (4 << 4), rdev->iv_dma);
	if (aad_len) {
		rtk_push_src(rdev, RTK_SRC_MORE | ((aad_len & 0x1fU) << 8),
			     rdev->aad_dma);
		if (aad_pad)
			rtk_push_src(rdev, RTK_SRC_MORE | ((aad_pad & 0xfU) << 8),
				     rdev->zero_dma);
	}
	for (i = 0; i < nsrc; i++) {
		bool is_last = (i + 1 == nsrc) && !data_pad;
		u32 w0 = (is_last ? RTK_SRC_END : RTK_SRC_MORE) |
			 ((src_segs[i].len & 0x3fffU) << 14);
		rtk_push_src(rdev, w0, src_segs[i].addr);
	}
	if (data_pad)
		rtk_push_src(rdev, RTK_SRC_END | ((data_pad & 0x3fffU) << 14),
			     rdev->zero_dma);

	ret = rtk_wait_done(rdev);
	if (!ret)
		rmb(); /* Order DMA completion before reading dst and icv */

	return ret;
}

static unsigned int rtk_build_contig_segs(dma_addr_t base, unsigned int len,
					  struct rtk_dma_seg *segs,
					  unsigned int max_segs)
{
	unsigned int count = 0;

	while (len && count < max_segs) {
		unsigned int take = min(len, RTK_MAX_HW_SEG);

		segs[count].addr = base;
		segs[count].len = take;
		count++;
		base += take;
		len -= take;
	}
	return len ? 0 : count;
}

static int rtk_hw_aes_gcm(struct rtk_crypto_dev *rdev, bool enc,
			  const u8 *key, unsigned int keylen,
			  const u8 *iv12, unsigned int aad_len,
			  unsigned int pt_len)
{
	struct rtk_dma_seg s[2], d[2];
	unsigned int nseg;

	if (pt_len > RTK_BOUNCE_MAX)
		return -EINVAL;
	nseg = rtk_build_contig_segs(rdev->src_dma, pt_len, s, ARRAY_SIZE(s));
	if (!nseg ||
	    rtk_build_contig_segs(rdev->dst_dma, pt_len, d, ARRAY_SIZE(d)) != nseg)
		return -EINVAL;

	return rtk_hw_aes_gcm_segs(rdev, enc, key, keylen, iv12, aad_len,
				   pt_len, s, nseg, d, nseg);
}

/*
 * Slice an already DMA-mapped scatterlist [skip .. skip + len) into hardware
 * 32-bit DMA segments (auto-splitting chunks > RTK_MAX_HW_SEG across descriptors
 * so full 16 KiB TLS 1.2/1.3 records and 64 KiB blocks run zero-copy).
 */
static unsigned int rtk_sg_slice_dma(struct scatterlist *sg, int mapped_nents,
				     unsigned int skip, unsigned int len,
				     struct rtk_dma_seg *segs,
				     unsigned int max_segs)
{
	struct scatterlist *cur;
	unsigned int count = 0, rem = len;
	int i;

	for_each_sg(sg, cur, mapped_nents, i) {
		dma_addr_t addr = sg_dma_address(cur);
		unsigned int slen = sg_dma_len(cur);

		if (!rem)
			break;
		if (skip >= slen) {
			skip -= slen;
			continue;
		}
		addr += skip;
		slen -= skip;
		skip = 0;

		while (rem && slen) {
			unsigned int take = min3(rem, slen, RTK_MAX_HW_SEG);

			if ((u64)addr + take > 0x100000000ULL)
				return 0;
			if (count >= max_segs)
				return 0;

			segs[count].addr = addr;
			segs[count].len = take;
			count++;
			addr += take;
			slen -= take;
			rem -= take;
		}
	}
	return rem ? 0 : count;
}

/* NIST SP 800-38A (AES-128-CBC) + SP 800-38D (AES-128-GCM) Known-Answer Test */
static int rtk_crypto_run_kat_locked(struct rtk_crypto_dev *rdev,
				     unsigned int iters)
{
	static const u8 cbc_key[16] = {
		0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6,
		0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c
	};
	static const u8 cbc_iv[16] = {
		0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
		0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f
	};
	static const u8 cbc_pt[16] = {
		0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96,
		0xe9, 0x3d, 0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a
	};
	static const u8 cbc_ct[16] = {
		0x76, 0x49, 0xab, 0xac, 0x81, 0x19, 0xb2, 0x46,
		0xce, 0xe9, 0x8e, 0x9b, 0x12, 0xe9, 0x19, 0x7d
	};
	static const u8 gcm_key[16] = {
		0xfe, 0xff, 0xe9, 0x92, 0x86, 0x65, 0x73, 0x1c,
		0x6d, 0x6a, 0x8f, 0x94, 0x67, 0x30, 0x83, 0x08
	};
	static const u8 gcm_iv[12] = {
		0xca, 0xfe, 0xba, 0xbe, 0xfa, 0xce, 0xdb, 0xad,
		0xde, 0xca, 0xf8, 0x88
	};
	static const u8 gcm_aad[20] = {
		0xfe, 0xed, 0xfa, 0xce, 0xde, 0xad, 0xbe, 0xef,
		0xfe, 0xed, 0xfa, 0xce, 0xde, 0xad, 0xbe, 0xef,
		0xab, 0xad, 0xda, 0xd2
	};
	static const u8 gcm_pt[32] = {
		0xd9, 0x31, 0x32, 0x25, 0xf8, 0x84, 0x06, 0xe5,
		0xa5, 0x59, 0x09, 0xc5, 0xaf, 0xf5, 0x26, 0x9a,
		0x86, 0xa7, 0xa9, 0x53, 0x15, 0x34, 0xf7, 0xda,
		0x2e, 0x4c, 0x30, 0x3d, 0x8a, 0x31, 0x8a, 0x72
	};
	static const u8 gcm_ct[32] = {
		0x42, 0x83, 0x1e, 0xc2, 0x21, 0x77, 0x74, 0x24,
		0x4b, 0x72, 0x21, 0xb7, 0x84, 0xd0, 0xd4, 0x9c,
		0xe3, 0xaa, 0x21, 0x2f, 0x2c, 0x02, 0xa4, 0xe0,
		0x35, 0xc1, 0x7e, 0x23, 0x29, 0xac, 0xa1, 0x2e
	};
	static const u8 gcm_tag[16] = {
		0xe1, 0x3e, 0x14, 0x34, 0x28, 0x5a, 0x94, 0x26,
		0xad, 0xdf, 0xbf, 0xc2, 0x70, 0xd2, 0x7f, 0x16
	};
	ktime_t t0 = ktime_get();
	unsigned int i;
	int err = 0;

	for (i = 0; i < iters; i++) {
		/* AES-128-CBC encrypt + decrypt */
		memcpy(rdev->src, cbc_pt, sizeof(cbc_pt));
		err = rtk_hw_aes_cbc(rdev, true, cbc_key, sizeof(cbc_key),
				     cbc_iv, sizeof(cbc_pt));
		if (err || memcmp(rdev->dst, cbc_ct, sizeof(cbc_ct))) {
			err = err ?: -EIO;
			break;
		}
		memcpy(rdev->src, cbc_ct, sizeof(cbc_ct));
		err = rtk_hw_aes_cbc(rdev, false, cbc_key, sizeof(cbc_key),
				     cbc_iv, sizeof(cbc_ct));
		if (err || memcmp(rdev->dst, cbc_pt, sizeof(cbc_pt))) {
			err = err ?: -EIO;
			break;
		}

		/* AES-128-GCM encrypt + decrypt (with 20B non-aligned AAD) */
		memcpy(rdev->aad, gcm_aad, sizeof(gcm_aad));
		memcpy(rdev->src, gcm_pt, sizeof(gcm_pt));
		err = rtk_hw_aes_gcm(rdev, true, gcm_key, sizeof(gcm_key),
				     gcm_iv, sizeof(gcm_aad), sizeof(gcm_pt));
		if (err || memcmp(rdev->dst, gcm_ct, sizeof(gcm_ct)) ||
		    memcmp(rdev->icv, gcm_tag, sizeof(gcm_tag))) {
			err = err ?: -EIO;
			break;
		}
		memcpy(rdev->src, gcm_ct, sizeof(gcm_ct));
		err = rtk_hw_aes_gcm(rdev, false, gcm_key, sizeof(gcm_key),
				     gcm_iv, sizeof(gcm_aad), sizeof(gcm_ct));
		if (err || memcmp(rdev->dst, gcm_pt, sizeof(gcm_pt)) ||
		    memcmp(rdev->icv, gcm_tag, sizeof(gcm_tag))) {
			err = err ?: -EIO;
			break;
		}
	}

	rdev->last_kat_ok = !err;
	rdev->last_kat_us = (u32)ktime_to_us(ktime_sub(ktime_get(), t0));
	return err;
}

static int rtk_process_skcipher_sg(struct rtk_crypto_dev *rdev,
				   struct skcipher_request *req,
				   struct rtk_cipher_ctx *ctx, bool enc)
{
	struct rtk_dma_seg src_segs[RTK_MAX_SG_FRAGS];
	struct rtk_dma_seg dst_segs[RTK_MAX_SG_FRAGS];
	bool inplace = (req->src == req->dst);
	int src_nents, dst_nents = 0, src_mapped, dst_mapped = 0;
	unsigned int nsrc, ndst;
	u8 next_iv[AES_BLOCK_SIZE];
	int err = -EAGAIN;

	if (!READ_ONCE(zero_copy) || req->cryptlen > RTK_MAX_HW_TOTAL)
		return -EAGAIN;

	src_nents = sg_nents_for_len(req->src, req->cryptlen);
	if (src_nents <= 0 || src_nents > RTK_MAX_SG_NENTS)
		return -EAGAIN;
	if (!inplace) {
		dst_nents = sg_nents_for_len(req->dst, req->cryptlen);
		if (dst_nents <= 0 || dst_nents > RTK_MAX_SG_NENTS)
			return -EAGAIN;
	}

	if (!enc)
		scatterwalk_map_and_copy(next_iv, req->src,
					 req->cryptlen - AES_BLOCK_SIZE,
					 AES_BLOCK_SIZE, 0);

	src_mapped = dma_map_sg(rdev->dev, req->src, src_nents,
				inplace ? DMA_BIDIRECTIONAL : DMA_TO_DEVICE);
	if (!src_mapped)
		return -EAGAIN;

	if (!inplace) {
		dst_mapped = dma_map_sg(rdev->dev, req->dst, dst_nents,
					DMA_FROM_DEVICE);
		if (!dst_mapped) {
			dma_unmap_sg(rdev->dev, req->src, src_nents,
				     DMA_TO_DEVICE);
			return -EAGAIN;
		}
	}

	nsrc = rtk_sg_slice_dma(req->src, src_mapped, 0, req->cryptlen,
				src_segs, RTK_MAX_SG_FRAGS);
	ndst = inplace ? nsrc :
	       rtk_sg_slice_dma(req->dst, dst_mapped, 0, req->cryptlen,
				dst_segs, RTK_MAX_SG_FRAGS);
	if (!nsrc || !ndst)
		goto unmap;

	err = rtk_hw_aes_cbc_segs(rdev, enc, ctx->key, ctx->keylen, req->iv,
				  req->cryptlen, src_segs, nsrc,
				  inplace ? src_segs : dst_segs, ndst);

unmap:
	if (!inplace)
		dma_unmap_sg(rdev->dev, req->dst, dst_nents, DMA_FROM_DEVICE);
	dma_unmap_sg(rdev->dev, req->src, src_nents,
		     inplace ? DMA_BIDIRECTIONAL : DMA_TO_DEVICE);

	if (!err) {
		if (enc)
			scatterwalk_map_and_copy(req->iv, req->dst,
						 req->cryptlen - AES_BLOCK_SIZE,
						 AES_BLOCK_SIZE, 0);
		else
			memcpy(req->iv, next_iv, AES_BLOCK_SIZE);
		atomic64_inc(&rdev->ops_sg);
	}
	memzero_explicit(rdev->key, AES_MAX_KEY_SIZE);
	memzero_explicit(next_iv, sizeof(next_iv));
	return err;
}

static int rtk_process_skcipher(struct rtk_crypto_dev *rdev,
				struct skcipher_request *req)
{
	struct crypto_skcipher *tfm = crypto_skcipher_reqtfm(req);
	struct rtk_cipher_ctx *ctx = crypto_skcipher_ctx(tfm);
	struct rtk_skcipher_reqctx *rctx = skcipher_request_ctx(req);
	u8 cur_iv[AES_BLOCK_SIZE];
	u8 next_iv[AES_BLOCK_SIZE];
	unsigned int off = 0;
	int err = 0;

	if (!req->cryptlen)
		return 0;

	atomic64_inc(&rdev->ops_cbc);

	/* Try zero-copy scatter-gather DMA first; fall back to bounce if needed. */
	err = rtk_process_skcipher_sg(rdev, req, ctx, rctx->enc);
	if (err != -EAGAIN)
		return err;

	err = 0;
	memcpy(cur_iv, req->iv, AES_BLOCK_SIZE);

	while (off < req->cryptlen) {
		unsigned int chunk = min_t(unsigned int, req->cryptlen - off,
					   RTK_MAX_HW_SEG);

		scatterwalk_map_and_copy(rdev->src, req->src, off, chunk, 0);
		if (!rctx->enc)
			memcpy(next_iv, rdev->src + chunk - AES_BLOCK_SIZE,
			       AES_BLOCK_SIZE);

		err = rtk_hw_aes_cbc(rdev, rctx->enc, ctx->key, ctx->keylen,
				     cur_iv, chunk);
		if (err)
			break;

		scatterwalk_map_and_copy(rdev->dst, req->dst, off, chunk, 1);
		if (rctx->enc)
			memcpy(cur_iv, rdev->dst + chunk - AES_BLOCK_SIZE,
			       AES_BLOCK_SIZE);
		else
			memcpy(cur_iv, next_iv, AES_BLOCK_SIZE);

		off += chunk;
	}

	if (!err) {
		memcpy(req->iv, cur_iv, AES_BLOCK_SIZE);
		atomic64_inc(&rdev->ops_bounce);
	}

	memzero_explicit(rdev->key, AES_MAX_KEY_SIZE);
	memzero_explicit(cur_iv, sizeof(cur_iv));
	memzero_explicit(next_iv, sizeof(next_iv));
	return err;
}

static void rtk_zero_sg_region(struct scatterlist *sg, unsigned int offset,
			       unsigned int len)
{
	static const u8 zero_buf[256];
	unsigned int pos = 0;

	while (pos < len) {
		unsigned int chunk = min_t(unsigned int, len - pos,
					   sizeof(zero_buf));

		scatterwalk_map_and_copy((void *)zero_buf, sg, offset + pos,
					 chunk, 1);
		pos += chunk;
	}
}

static int rtk_process_aead_sg(struct rtk_crypto_dev *rdev,
			       struct aead_request *req,
			       struct rtk_aead_ctx *ctx, bool enc,
			       const u8 *iv12, unsigned int aad_len,
			       unsigned int pt_len, unsigned int authsize,
			       const u8 *expected_tag)
{
	struct rtk_dma_seg src_segs[RTK_MAX_SG_FRAGS];
	struct rtk_dma_seg dst_segs[RTK_MAX_SG_FRAGS];
	bool inplace = (req->src == req->dst);
	unsigned int src_total = req->assoclen + pt_len;
	unsigned int dst_total = req->assoclen + pt_len;
	int src_nents, dst_nents = 0, src_mapped, dst_mapped = 0;
	unsigned int nsrc, ndst;
	int err = -EAGAIN;

	if (!READ_ONCE(zero_copy) || pt_len > RTK_MAX_HW_TOTAL)
		return -EAGAIN;

	src_nents = sg_nents_for_len(req->src, src_total);
	if (src_nents <= 0 || src_nents > RTK_MAX_SG_NENTS)
		return -EAGAIN;
	if (!inplace) {
		dst_nents = sg_nents_for_len(req->dst, dst_total);
		if (dst_nents <= 0 || dst_nents > RTK_MAX_SG_NENTS)
			return -EAGAIN;
	}

	src_mapped = dma_map_sg(rdev->dev, req->src, src_nents,
				inplace ? DMA_BIDIRECTIONAL : DMA_TO_DEVICE);
	if (!src_mapped)
		return -EAGAIN;

	if (!inplace) {
		dst_mapped = dma_map_sg(rdev->dev, req->dst, dst_nents,
					DMA_FROM_DEVICE);
		if (!dst_mapped) {
			dma_unmap_sg(rdev->dev, req->src, src_nents,
				     DMA_TO_DEVICE);
			return -EAGAIN;
		}
	}

	nsrc = rtk_sg_slice_dma(req->src, src_mapped, req->assoclen, pt_len,
				src_segs, RTK_MAX_SG_FRAGS);
	ndst = inplace ? nsrc :
	       rtk_sg_slice_dma(req->dst, dst_mapped, req->assoclen, pt_len,
				dst_segs, RTK_MAX_SG_FRAGS);
	if (!nsrc || !ndst)
		goto unmap;

	err = rtk_hw_aes_gcm_segs(rdev, enc, ctx->key, ctx->keylen, iv12,
				  aad_len, pt_len, src_segs, nsrc,
				  inplace ? src_segs : dst_segs, ndst);

unmap:
	if (!inplace)
		dma_unmap_sg(rdev->dev, req->dst, dst_nents, DMA_FROM_DEVICE);
	dma_unmap_sg(rdev->dev, req->src, src_nents,
		     inplace ? DMA_BIDIRECTIONAL : DMA_TO_DEVICE);

	if (!err) {
		if (!enc && crypto_memneq(rdev->icv, expected_tag, authsize)) {
			rtk_zero_sg_region(req->dst, req->assoclen, pt_len);
			err = -EBADMSG;
		} else if (enc) {
			scatterwalk_map_and_copy(rdev->icv, req->dst,
						 req->assoclen + pt_len,
						 authsize, 1);
		}
		if (!err)
			atomic64_inc(&rdev->ops_sg);
	} else if (!enc && err != -EAGAIN) {
		rtk_zero_sg_region(req->dst, req->assoclen, pt_len);
	}
	return err;
}

static int rtk_process_aead(struct rtk_crypto_dev *rdev,
			    struct aead_request *req)
{
	struct crypto_aead *tfm = crypto_aead_reqtfm(req);
	struct rtk_aead_ctx *ctx = crypto_aead_ctx(tfm);
	struct rtk_aead_reqctx *rctx = aead_request_ctx(req);
	unsigned int authsize = crypto_aead_authsize(tfm);
	unsigned int aad_len = ctx->is_rfc4106 ? req->assoclen - 8 : req->assoclen;
	unsigned int pt_len = rctx->enc ? req->cryptlen : req->cryptlen - authsize;
	u8 iv12[GCM_AES_IV_SIZE];
	u8 expected_tag[AES_BLOCK_SIZE];
	int err;

	atomic64_inc(&rdev->ops_gcm);

	if (ctx->is_rfc4106) {
		memcpy(iv12, ctx->salt, 4);
		memcpy(iv12 + 4, req->iv, 8);
	} else {
		memcpy(iv12, req->iv, GCM_AES_IV_SIZE);
	}

	if (aad_len)
		scatterwalk_map_and_copy(rdev->aad, req->src, 0, aad_len, 0);

	if (!rctx->enc)
		scatterwalk_map_and_copy(expected_tag, req->src,
					 req->assoclen + pt_len, authsize, 0);

	/* Zero-copy scatter-gather DMA for payload (AAD <= 31B stays in coherent pool). */
	err = rtk_process_aead_sg(rdev, req, ctx, rctx->enc, iv12, aad_len,
				  pt_len, authsize, expected_tag);
	if (err == -EAGAIN && pt_len <= RTK_BOUNCE_MAX) {
		scatterwalk_map_and_copy(rdev->src, req->src, req->assoclen,
					 pt_len, 0);
		err = rtk_hw_aes_gcm(rdev, rctx->enc, ctx->key, ctx->keylen,
				     iv12, aad_len, pt_len);
		if (!err) {
			if (!rctx->enc &&
			    crypto_memneq(rdev->icv, expected_tag, authsize)) {
				memzero_explicit(rdev->dst, pt_len);
				err = -EBADMSG;
			} else {
				scatterwalk_map_and_copy(rdev->dst, req->dst,
							 req->assoclen, pt_len,
							 1);
				if (rctx->enc)
					scatterwalk_map_and_copy(
						rdev->icv, req->dst,
						req->assoclen + pt_len,
						authsize, 1);
				atomic64_inc(&rdev->ops_bounce);
			}
		}
	}

	memzero_explicit(iv12, sizeof(iv12));
	memzero_explicit(expected_tag, sizeof(expected_tag));
	return err;
}

static int rtk_cbc_fallback_sync(struct skcipher_request *req,
				 struct rtk_cipher_ctx *ctx, bool enc)
{
	struct rtk_skcipher_reqctx *rctx = skcipher_request_ctx(req);

	if (!ctx->fallback)
		return -EBUSY;
	skcipher_request_set_tfm(&rctx->fb_req, ctx->fallback);
	skcipher_request_set_callback(&rctx->fb_req, 0, NULL, NULL);
	skcipher_request_set_crypt(&rctx->fb_req, req->src, req->dst,
				   req->cryptlen, req->iv);
	return enc ? crypto_skcipher_encrypt(&rctx->fb_req) :
		     crypto_skcipher_decrypt(&rctx->fb_req);
}

static int rtk_aead_fallback_sync(struct aead_request *req,
				  struct rtk_aead_ctx *ctx, bool enc)
{
	struct rtk_aead_reqctx *rctx = aead_request_ctx(req);

	if (!ctx->fallback)
		return -EBUSY;
	aead_request_set_tfm(&rctx->fb_req, ctx->fallback);
	aead_request_set_callback(&rctx->fb_req, 0, NULL, NULL);
	aead_request_set_crypt(&rctx->fb_req, req->src, req->dst,
			       req->cryptlen, req->iv);
	aead_request_set_ad(&rctx->fb_req, req->assoclen);
	return enc ? crypto_aead_encrypt(&rctx->fb_req) :
		     crypto_aead_decrypt(&rctx->fb_req);
}

static bool rtk_try_reserve_hw(struct rtk_crypto_dev *rdev)
{
	unsigned int limit = READ_ONCE(rdev->max_hw_queue);
	int cur = atomic_read(&rdev->inflight);

	while (cur < (int)limit) {
		if (atomic_try_cmpxchg(&rdev->inflight, &cur, cur + 1))
			return true;
	}
	return false;
}

static void rtk_crypto_work_handler(struct work_struct *work)
{
	struct rtk_crypto_dev *rdev =
		container_of(work, struct rtk_crypto_dev, work);

	for (;;) {
		struct crypto_async_request *areq, *backlog;
		unsigned long flags;
		bool is_sk;
		int err;

		spin_lock_irqsave(&rdev->q_lock, flags);
		backlog = crypto_get_backlog(&rdev->queue);
		areq = crypto_dequeue_request(&rdev->queue);
		spin_unlock_irqrestore(&rdev->q_lock, flags);

		if (!areq)
			break;
		if (backlog) {
			local_bh_disable();
			crypto_request_complete(backlog, -EINPROGRESS);
			local_bh_enable();
		}

		is_sk = (crypto_tfm_alg_type(areq->tfm) ==
			 CRYPTO_ALG_TYPE_SKCIPHER);

		mutex_lock(&rdev->hw_lock);
		if (rdev->pe_owned) {
			mutex_unlock(&rdev->hw_lock);
			atomic64_inc(&rdev->ops_pe_fallback);
			if (is_sk) {
				struct skcipher_request *sreq =
					skcipher_request_cast(areq);
				struct rtk_cipher_ctx *ctx =
					crypto_skcipher_ctx(crypto_skcipher_reqtfm(sreq));
				struct rtk_skcipher_reqctx *rctx =
					skcipher_request_ctx(sreq);

				err = rtk_cbc_fallback_sync(sreq, ctx, rctx->enc);
			} else {
				struct aead_request *areq_aead =
					container_of(areq, struct aead_request, base);
				struct rtk_aead_ctx *ctx =
					crypto_aead_ctx(crypto_aead_reqtfm(areq_aead));
				struct rtk_aead_reqctx *rctx =
					aead_request_ctx(areq_aead);

				err = rtk_aead_fallback_sync(areq_aead, ctx, rctx->enc);
			}
		} else if (is_sk) {
			struct skcipher_request *sreq =
				skcipher_request_cast(areq);

			err = rtk_process_skcipher(rdev, sreq);
			mutex_unlock(&rdev->hw_lock);
		} else {
			struct aead_request *areq_aead =
				container_of(areq, struct aead_request, base);

			err = rtk_process_aead(rdev, areq_aead);
			mutex_unlock(&rdev->hw_lock);
			if (err == -EAGAIN) {
				struct rtk_aead_ctx *ctx =
					crypto_aead_ctx(crypto_aead_reqtfm(areq_aead));
				struct rtk_aead_reqctx *rctx =
					aead_request_ctx(areq_aead);

				atomic64_inc(&rdev->ops_overflow_cpu);
				err = rtk_aead_fallback_sync(areq_aead, ctx, rctx->enc);
			}
		}

		atomic_dec(&rdev->inflight);

		local_bh_disable();
		crypto_request_complete(areq, err);
		local_bh_enable();
	}
}

static int rtk_enqueue_req(struct rtk_crypto_dev *rdev,
			   struct crypto_async_request *areq)
{
	unsigned long flags;
	int err;

	spin_lock_irqsave(&rdev->q_lock, flags);
	err = crypto_enqueue_request(&rdev->queue, areq);
	spin_unlock_irqrestore(&rdev->q_lock, flags);

	if (err == -ENOSPC) {
		atomic_dec(&rdev->inflight);
		return err;
	}

	queue_work(rdev->wq, &rdev->work);
	return err;
}

static int rtk_cbc_setkey(struct crypto_skcipher *tfm, const u8 *key,
			  unsigned int keylen)
{
	struct rtk_cipher_ctx *ctx = crypto_skcipher_ctx(tfm);
	int err;

	err = aes_check_keylen(keylen);
	if (err)
		return err;

	memcpy(ctx->key, key, keylen);
	ctx->keylen = keylen;
	if (ctx->fallback)
		return crypto_skcipher_setkey(ctx->fallback, key, keylen);
	return 0;
}

static int rtk_cbc_fallback(struct skcipher_request *req,
			    struct rtk_cipher_ctx *ctx, bool enc)
{
	struct rtk_skcipher_reqctx *rctx = skcipher_request_ctx(req);

	skcipher_request_set_tfm(&rctx->fb_req, ctx->fallback);
	skcipher_request_set_callback(&rctx->fb_req, req->base.flags,
				      req->base.complete, req->base.data);
	skcipher_request_set_crypt(&rctx->fb_req, req->src, req->dst,
				   req->cryptlen, req->iv);
	return enc ? crypto_skcipher_encrypt(&rctx->fb_req) :
		     crypto_skcipher_decrypt(&rctx->fb_req);
}

static int rtk_cbc_crypt(struct skcipher_request *req, bool enc)
{
	struct crypto_skcipher *tfm = crypto_skcipher_reqtfm(req);
	struct rtk_cipher_ctx *ctx = crypto_skcipher_ctx(tfm);
	struct rtk_skcipher_reqctx *rctx = skcipher_request_ctx(req);
	struct rtk_crypto_dev *rdev = ctx->rdev;
	unsigned int mode;
	int err;

	if (!req->cryptlen)
		return 0;
	if (!IS_ALIGNED(req->cryptlen, AES_BLOCK_SIZE))
		return -EINVAL;

	if (READ_ONCE(rdev->ready) && ctx->fallback) {
		if (READ_ONCE(rdev->pe_owned)) {
			atomic64_inc(&rdev->ops_pe_fallback);
			return rtk_cbc_fallback(req, ctx, enc);
		}
		mode = READ_ONCE(rdev->offload_mode);
		if (mode == RTK_CRYPTO_MODE_CPU) {
			atomic64_inc(&rdev->ops_cpu_bypass);
			return rtk_cbc_fallback(req, ctx, enc);
		}
		if (mode == RTK_CRYPTO_MODE_HYBRID) {
			if (req->cryptlen < READ_ONCE(rdev->min_hw_bytes)) {
				atomic64_inc(&rdev->ops_small_cpu);
				return rtk_cbc_fallback(req, ctx, enc);
			}
			if (!rtk_try_reserve_hw(rdev)) {
				atomic64_inc(&rdev->ops_overflow_cpu);
				return rtk_cbc_fallback(req, ctx, enc);
			}
			goto reserved;
		}
	}

	atomic_inc(&rdev->inflight);
reserved:
	rctx->enc = enc;
	err = rtk_enqueue_req(rdev, &req->base);
	if (err == -ENOSPC && ctx->fallback) {
		atomic64_inc(&rdev->ops_overflow_cpu);
		return rtk_cbc_fallback(req, ctx, enc);
	}
	return err;
}

static int rtk_cbc_encrypt(struct skcipher_request *req)
{
	return rtk_cbc_crypt(req, true);
}

static int rtk_cbc_decrypt(struct skcipher_request *req)
{
	return rtk_cbc_crypt(req, false);
}

static int rtk_cbc_init_tfm(struct crypto_skcipher *tfm)
{
	struct skcipher_alg *alg = crypto_skcipher_alg(tfm);
	struct rtk_skcipher_alg *ralg =
		container_of(alg, struct rtk_skcipher_alg, alg);
	struct rtk_cipher_ctx *ctx = crypto_skcipher_ctx(tfm);
	struct crypto_skcipher *fb;

	fb = crypto_alloc_skcipher("cbc(aes)", 0,
				   CRYPTO_ALG_NEED_FALLBACK | CRYPTO_ALG_ASYNC);
	if (IS_ERR(fb))
		return PTR_ERR(fb);

	ctx->rdev = ralg->rdev;
	ctx->fallback = fb;
	crypto_skcipher_set_reqsize(tfm, sizeof(struct rtk_skcipher_reqctx) +
					 crypto_skcipher_reqsize(fb));
	return 0;
}

static void rtk_cbc_exit_tfm(struct crypto_skcipher *tfm)
{
	struct rtk_cipher_ctx *ctx = crypto_skcipher_ctx(tfm);

	crypto_free_skcipher(ctx->fallback);
	memzero_explicit(ctx->key, sizeof(ctx->key));
}

static int rtk_aead_setkey(struct crypto_aead *tfm, const u8 *key,
			   unsigned int keylen)
{
	struct rtk_aead_ctx *ctx = crypto_aead_ctx(tfm);
	unsigned int aes_keylen = keylen;
	int err;

	if (ctx->is_rfc4106) {
		if (keylen < 4)
			return -EINVAL;
		aes_keylen = keylen - 4;
	}

	err = aes_check_keylen(aes_keylen);
	if (err)
		return err;

	memcpy(ctx->key, key, aes_keylen);
	if (ctx->is_rfc4106)
		memcpy(ctx->salt, key + aes_keylen, 4);
	ctx->keylen = aes_keylen;

	if (ctx->fallback)
		return crypto_aead_setkey(ctx->fallback, key, keylen);
	return 0;
}

static int rtk_aead_setauthsize(struct crypto_aead *tfm, unsigned int authsize)
{
	struct rtk_aead_ctx *ctx = crypto_aead_ctx(tfm);
	int err;

	err = ctx->is_rfc4106 ? crypto_rfc4106_check_authsize(authsize) :
				crypto_gcm_check_authsize(authsize);
	if (err)
		return err;

	ctx->authsize = authsize;
	if (ctx->fallback)
		return crypto_aead_setauthsize(ctx->fallback, authsize);
	return 0;
}

static int rtk_aead_fallback(struct aead_request *req,
			     struct rtk_aead_ctx *ctx, bool enc)
{
	struct rtk_aead_reqctx *rctx = aead_request_ctx(req);

	aead_request_set_tfm(&rctx->fb_req, ctx->fallback);
	aead_request_set_callback(&rctx->fb_req, req->base.flags,
				  req->base.complete, req->base.data);
	aead_request_set_crypt(&rctx->fb_req, req->src, req->dst,
			       req->cryptlen, req->iv);
	aead_request_set_ad(&rctx->fb_req, req->assoclen);
	return enc ? crypto_aead_encrypt(&rctx->fb_req) :
		     crypto_aead_decrypt(&rctx->fb_req);
}

static int rtk_aead_crypt(struct aead_request *req, bool enc)
{
	struct crypto_aead *tfm = crypto_aead_reqtfm(req);
	struct rtk_aead_ctx *ctx = crypto_aead_ctx(tfm);
	struct rtk_aead_reqctx *rctx = aead_request_ctx(req);
	struct rtk_crypto_dev *rdev = ctx->rdev;
	unsigned int authsize = crypto_aead_authsize(tfm);
	unsigned int aad_len, pt_len, mode;
	int err;

	if (ctx->is_rfc4106) {
		err = crypto_ipsec_check_assoclen(req->assoclen);
		if (err)
			return err;
		aad_len = req->assoclen - 8;
	} else {
		aad_len = req->assoclen;
	}

	if (!enc && req->cryptlen < authsize)
		return -EINVAL;

	pt_len = enc ? req->cryptlen : req->cryptlen - authsize;
	if (!pt_len || pt_len > RTK_MAX_HW_TOTAL || aad_len > RTK_MAX_HW_AAD)
		return rtk_aead_fallback(req, ctx, enc);

	if (READ_ONCE(rdev->ready) && ctx->fallback) {
		if (READ_ONCE(rdev->pe_owned)) {
			atomic64_inc(&rdev->ops_pe_fallback);
			return rtk_aead_fallback(req, ctx, enc);
		}
		mode = READ_ONCE(rdev->offload_mode);
		if (mode == RTK_CRYPTO_MODE_CPU) {
			atomic64_inc(&rdev->ops_cpu_bypass);
			return rtk_aead_fallback(req, ctx, enc);
		}
		if (mode == RTK_CRYPTO_MODE_HYBRID) {
			if (pt_len < READ_ONCE(rdev->min_hw_bytes)) {
				atomic64_inc(&rdev->ops_small_cpu);
				return rtk_aead_fallback(req, ctx, enc);
			}
			if (!rtk_try_reserve_hw(rdev)) {
				atomic64_inc(&rdev->ops_overflow_cpu);
				return rtk_aead_fallback(req, ctx, enc);
			}
			goto reserved;
		}
	}

	atomic_inc(&rdev->inflight);
reserved:
	rctx->enc = enc;
	err = rtk_enqueue_req(rdev, &req->base);
	if (err == -ENOSPC && ctx->fallback) {
		atomic64_inc(&rdev->ops_overflow_cpu);
		return rtk_aead_fallback(req, ctx, enc);
	}
	return err;
}

static int rtk_aead_encrypt(struct aead_request *req)
{
	return rtk_aead_crypt(req, true);
}

static int rtk_aead_decrypt(struct aead_request *req)
{
	return rtk_aead_crypt(req, false);
}

static int rtk_aead_init_tfm(struct crypto_aead *tfm)
{
	struct aead_alg *alg = crypto_aead_alg(tfm);
	struct rtk_aead_alg *ralg =
		container_of(alg, struct rtk_aead_alg, alg);
	struct rtk_aead_ctx *ctx = crypto_aead_ctx(tfm);
	const char *fb_name = ralg->is_rfc4106 ? "rfc4106(gcm(aes))" :
						 "gcm(aes)";
	struct crypto_aead *fb;

	fb = crypto_alloc_aead(fb_name, 0,
			       CRYPTO_ALG_NEED_FALLBACK | CRYPTO_ALG_ASYNC);
	if (IS_ERR(fb))
		return PTR_ERR(fb);

	ctx->rdev = ralg->rdev;
	ctx->is_rfc4106 = ralg->is_rfc4106;
	ctx->fallback = fb;
	crypto_aead_set_reqsize(tfm, sizeof(struct rtk_aead_reqctx) +
				     crypto_aead_reqsize(fb));
	return 0;
}

static void rtk_aead_exit_tfm(struct crypto_aead *tfm)
{
	struct rtk_aead_ctx *ctx = crypto_aead_ctx(tfm);

	crypto_free_aead(ctx->fallback);
	memzero_explicit(ctx->key, sizeof(ctx->key));
	memzero_explicit(ctx->salt, sizeof(ctx->salt));
}

/* -------------------------------------------------------------------------
 * Safe div_crypto_clk scaling with automatic KAT verification & rollback
 * ------------------------------------------------------------------------- */
static int rtk_crypto_set_clock_mhz(struct rtk_crypto_dev *rdev,
				    unsigned int mhz)
{
	unsigned long old_rate, new_rate;
	int err;

	if (!rdev->clk)
		return -EOPNOTSUPP;
	if (mhz < RTK_CLK_MIN_MHZ || mhz > RTK_CLK_MAX_MHZ)
		return -EINVAL;

	flush_work(&rdev->work);
	mutex_lock(&rdev->hw_lock);
	if (rdev->pe_owned) {
		mutex_unlock(&rdev->hw_lock);
		return -EBUSY;
	}

	old_rate = clk_get_rate(rdev->clk);
	err = clk_set_rate(rdev->clk, (unsigned long)mhz * 1000000UL);
	if (err) {
		mutex_unlock(&rdev->hw_lock);
		return err;
	}
	udelay(50);
	rtk_hw_init(rdev);

	/* Run 10 iterations of CBC + GCM encrypt/decrypt KAT at the new rate */
	err = rtk_crypto_run_kat_locked(rdev, 10);
	new_rate = clk_get_rate(rdev->clk);
	if (err) {
		dev_warn(rdev->dev,
			 "KAT failed at %lu Hz (%d), rolling back to %lu Hz\n",
			 new_rate, err, old_rate);
		clk_set_rate(rdev->clk, old_rate);
		udelay(50);
		rtk_hw_init(rdev);
		rtk_crypto_run_kat_locked(rdev, 2);
		mutex_unlock(&rdev->hw_lock);
		return -EIO;
	}

	dev_info(rdev->dev,
		 "div_crypto_clk scaled %lu -> %lu Hz (KAT 10x pass in %u us)\n",
		 old_rate, new_rate, rdev->last_kat_us);
	mutex_unlock(&rdev->hw_lock);
	return 0;
}

/* -------------------------------------------------------------------------
 * Exclusive PE0/PE1 Handover API
 * ------------------------------------------------------------------------- */
int rtk_crypto_pe_acquire(u32 *rev_out, unsigned long *clk_hz_out)
{
	struct rtk_crypto_dev *rdev;

	mutex_lock(&rtk_crypto_global_lock);
	rdev = rtk_crypto_gdev;
	if (!rdev) {
		mutex_unlock(&rtk_crypto_global_lock);
		return -ENODEV;
	}

	/* Route new ARM requests to fallback before draining the workqueue */
	if (READ_ONCE(rdev->pe_owned)) {
		mutex_unlock(&rtk_crypto_global_lock);
		return -EBUSY;
	}
	WRITE_ONCE(rdev->pe_owned, true);
	flush_work(&rdev->work);

	mutex_lock(&rdev->hw_lock);
	if (rdev->irq > 0)
		disable_irq(rdev->irq);
	rtk_hw_init_mode(rdev, false);	/* PROTECT BIT(4)=1, IRQ_CTRL=0xffff */
	if (rev_out)
		*rev_out = rdev->rev;
	if (clk_hz_out)
		*clk_hz_out = rdev->clk ? clk_get_rate(rdev->clk) : 100000000UL;
	mutex_unlock(&rdev->hw_lock);
	mutex_unlock(&rtk_crypto_global_lock);

	dev_info(rdev->dev,
		 "exclusive ownership handed to PE (ARM crypto routed to fallback)\n");
	return 0;
}
EXPORT_SYMBOL_GPL(rtk_crypto_pe_acquire);

void rtk_crypto_pe_release(void)
{
	struct rtk_crypto_dev *rdev;

	mutex_lock(&rtk_crypto_global_lock);
	rdev = rtk_crypto_gdev;
	if (!rdev || !READ_ONCE(rdev->pe_owned)) {
		mutex_unlock(&rtk_crypto_global_lock);
		return;
	}

	mutex_lock(&rdev->hw_lock);
	WRITE_ONCE(rdev->pe_owned, false);
	rtk_hw_init_mode(rdev, true);
	if (rdev->irq > 0)
		enable_irq(rdev->irq);
	mutex_unlock(&rdev->hw_lock);
	mutex_unlock(&rtk_crypto_global_lock);

	dev_info(rdev->dev, "exclusive ownership returned from PE to ARM\n");
}
EXPORT_SYMBOL_GPL(rtk_crypto_pe_release);

bool rtk_crypto_pe_is_owned(void)
{
	struct rtk_crypto_dev *rdev = READ_ONCE(rtk_crypto_gdev);

	return rdev && READ_ONCE(rdev->pe_owned);
}
EXPORT_SYMBOL_GPL(rtk_crypto_pe_is_owned);

/* -------------------------------------------------------------------------
 * In-kernel micro-benchmark (1K/4K/16K/64K AES-128-GCM + TLS 1.3 16385B check)
 * ------------------------------------------------------------------------- */
static u32 rtk_calc_kbps(u64 bytes, s64 ns)
{
	if (ns <= 0)
		return 0;
	/* (bytes * 1e9 / ns) / 1000 = bytes * 1e6 / ns */
	return (u32)div64_u64(bytes * 1000000ULL, (u64)ns);
}

static int rtk_bench_ce_gcm(struct crypto_aead *tfm, struct aead_request *req,
			    u8 *aux, const u8 *aad, unsigned int aad_len,
			    const u8 *iv, u8 *src, u8 *dst, u8 *tag_out,
			    unsigned int size, u32 *kbps_out)
{
	/*
	 * All scatterlist buffers must live in linear kmalloc RAM (never stack
	 * or .rodata under ARM64 VMAP_STACK) so virt_to_page()/flush_dcache_page
	 * resolve valid struct page pointers.
	 */
	u8 *aad_buf = aux;		/* [0..15]  */
	u8 *dummy_tag = aux + 16;	/* [16..31] */
	u8 *out_tag = aux + 32;		/* [32..47] */
	u8 *iv_copy = aux + 48;		/* [48..63] */
	struct scatterlist s_sg[3], d_sg[3];
	ktime_t t0, now;
	u64 iters = 0;
	int err = 0;

	memcpy(aad_buf, aad, aad_len);
	memset(dummy_tag, 0, AES_BLOCK_SIZE);
	memset(out_tag, 0, AES_BLOCK_SIZE);

	sg_init_table(s_sg, 3);
	sg_set_buf(&s_sg[0], aad_buf, aad_len);
	sg_set_buf(&s_sg[1], src, size);
	sg_set_buf(&s_sg[2], dummy_tag, AES_BLOCK_SIZE);

	sg_init_table(d_sg, 3);
	sg_set_buf(&d_sg[0], aad_buf, aad_len);
	sg_set_buf(&d_sg[1], dst, size);
	sg_set_buf(&d_sg[2], out_tag, AES_BLOCK_SIZE);

	t0 = ktime_get();
	do {
		memcpy(iv_copy, iv, GCM_AES_IV_SIZE);
		aead_request_set_callback(req, 0, NULL, NULL);
		aead_request_set_crypt(req, s_sg, d_sg, size, iv_copy);
		aead_request_set_ad(req, aad_len);
		err = crypto_aead_encrypt(req);
		if (err)
			return err;
		iters++;
		now = ktime_get();
	} while (kbps_out && ktime_to_us(ktime_sub(now, t0)) < 15000 &&
		 iters < 20000);

	memcpy(tag_out, out_tag, AES_BLOCK_SIZE);
	if (kbps_out)
		*kbps_out = rtk_calc_kbps(iters * (u64)size,
					  ktime_to_ns(ktime_sub(now, t0)));
	return 0;
}

static int rtk_bench_hw_gcm(struct rtk_crypto_dev *rdev,
			    const u8 *key, const u8 *iv,
			    const u8 *aad, unsigned int aad_len,
			    u8 *src, dma_addr_t src_dma,
			    u8 *dst, dma_addr_t dst_dma,
			    const u8 *ref_dst, const u8 *ref_tag,
			    unsigned int size, bool polled,
			    u32 *kbps_out, bool *verified_out)
{
	struct rtk_dma_seg s_segs[RTK_MAX_SG_FRAGS], d_segs[RTK_MAX_SG_FRAGS];
	unsigned int nseg;
	ktime_t t0, now;
	u64 iters = 0;
	int err = 0;

	nseg = rtk_build_contig_segs(src_dma, size, s_segs, ARRAY_SIZE(s_segs));
	if (!nseg ||
	    rtk_build_contig_segs(dst_dma, size, d_segs, ARRAY_SIZE(d_segs)) != nseg)
		return -EINVAL;

	memcpy(rdev->aad, aad, aad_len);
	WRITE_ONCE(use_irq, !polled);
	if (polled) {
		writel(RTK_IRQ_MASK_ALL, rdev->base + RTK_REG_IRQ_CTRL);
		if (rdev->irq > 0)
			synchronize_irq(rdev->irq);
		writel(RTK_STAT_DONE, rdev->base + RTK_REG_CTRL_STAT);
	} else if (rdev->irq > 0) {
		writel(RTK_STAT_DONE, rdev->base + RTK_REG_CTRL_STAT);
		writel(RTK_IRQ_UNMASK_ALL, rdev->base + RTK_REG_IRQ_CTRL);
	}

	t0 = ktime_get();
	do {
		dma_sync_single_for_device(rdev->dev, src_dma, size,
					   DMA_TO_DEVICE);
		dma_sync_single_for_device(rdev->dev, dst_dma, size,
					   DMA_FROM_DEVICE);
		err = rtk_hw_aes_gcm_segs(rdev, true, key, AES_KEYSIZE_128,
					  iv, aad_len, size,
					  s_segs, nseg, d_segs, nseg);
		if (err)
			return err;
		dma_sync_single_for_cpu(rdev->dev, dst_dma, size,
					DMA_FROM_DEVICE);
		if (iters == 0 && ref_dst && ref_tag) {
			bool match = !memcmp(dst, ref_dst, size) &&
				     !memcmp(rdev->icv, ref_tag, AES_BLOCK_SIZE);
			if (verified_out)
				*verified_out = match;
			if (!match)
				return -EIO;
		}
		iters++;
		now = ktime_get();
	} while (kbps_out && ktime_to_us(ktime_sub(now, t0)) < 15000 &&
		 iters < 20000);

	if (kbps_out)
		*kbps_out = rtk_calc_kbps(iters * (u64)size,
					  ktime_to_ns(ktime_sub(now, t0)));
	return 0;
}

static int rtk_crypto_run_bench_locked(struct rtk_crypto_dev *rdev)
{
	static const unsigned int sizes[RTK_BENCH_SIZES] = {
		1024, 4096, 16384, 65536
	};
	static const u8 key[AES_KEYSIZE_128] = {
		0xfe, 0xff, 0xe9, 0x92, 0x86, 0x65, 0x73, 0x1c,
		0x6d, 0x6a, 0x8f, 0x94, 0x67, 0x30, 0x83, 0x08
	};
	static const u8 iv[GCM_AES_IV_SIZE] = {
		0xca, 0xfe, 0xba, 0xbe, 0xfa, 0xce, 0xdb, 0xad,
		0xde, 0xca, 0xf8, 0x88
	};
	static const u8 aad_tls12[13] = {
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
		0x17, 0x03, 0x03, 0x40, 0x00
	};
	static const u8 aad_tls13[5] = { 0x17, 0x03, 0x03, 0x40, 0x11 };
	bool saved_use_irq = READ_ONCE(use_irq);
	struct crypto_aead *ce_tfm = NULL;
	struct aead_request *ce_req = NULL;
	u8 *src = NULL, *dst = NULL, *ref = NULL, *aux = NULL;
	u8 ref_tag[AES_BLOCK_SIZE];
	dma_addr_t src_dma = 0, dst_dma = 0;
	bool src_mapped = false, dst_mapped = false;
	unsigned int i;
	bool tls13_ok = false;
	int err = 0;

	ce_tfm = crypto_alloc_aead("gcm(aes)", 0,
				   CRYPTO_ALG_NEED_FALLBACK | CRYPTO_ALG_ASYNC);
	if (IS_ERR(ce_tfm))
		return PTR_ERR(ce_tfm);
	err = crypto_aead_setkey(ce_tfm, key, sizeof(key));
	if (!err)
		err = crypto_aead_setauthsize(ce_tfm, AES_BLOCK_SIZE);
	if (err)
		goto out;
	ce_req = aead_request_alloc(ce_tfm, GFP_KERNEL);
	if (!ce_req) {
		err = -ENOMEM;
		goto out;
	}

	src = kmalloc(SZ_64K, GFP_KERNEL);
	dst = kmalloc(SZ_64K, GFP_KERNEL);
	ref = kmalloc(SZ_64K, GFP_KERNEL);
	aux = kzalloc(64, GFP_KERNEL);
	if (!src || !dst || !ref || !aux) {
		err = -ENOMEM;
		goto out;
	}
	for (i = 0; i < SZ_64K; i++)
		src[i] = (u8)((i * 37U + 0x5aU) & 0xffU);

	src_dma = dma_map_single(rdev->dev, src, SZ_64K, DMA_TO_DEVICE);
	if (dma_mapping_error(rdev->dev, src_dma)) {
		err = -ENOMEM;
		goto out;
	}
	src_mapped = true;
	if ((u64)src_dma + SZ_64K > 0x100000000ULL) {
		err = -ENOMEM;
		goto out;
	}
	dst_dma = dma_map_single(rdev->dev, dst, SZ_64K, DMA_FROM_DEVICE);
	if (dma_mapping_error(rdev->dev, dst_dma)) {
		err = -ENOMEM;
		goto out;
	}
	dst_mapped = true;
	if ((u64)dst_dma + SZ_64K > 0x100000000ULL) {
		err = -ENOMEM;
		goto out;
	}

	/* First verify non-16B-aligned TLS 1.3 max record (16385B + 5B AAD) */
	err = rtk_bench_ce_gcm(ce_tfm, ce_req, aux, aad_tls13,
			       sizeof(aad_tls13), iv, src, ref, ref_tag,
			       16385, NULL);
	if (!err)
		err = rtk_bench_hw_gcm(rdev, key, iv, aad_tls13,
				       sizeof(aad_tls13), src, src_dma,
				       dst, dst_dma, ref, ref_tag, 16385,
				       true, NULL, &tls13_ok);
	rdev->bench_tls13_ok = (!err && tls13_ok);
	err = 0;

	for (i = 0; i < RTK_BENCH_SIZES; i++) {
		unsigned int sz = sizes[i];
		u32 ce_kbps = 0, poll_kbps = 0, irq_kbps = 0;
		bool v_poll = false, v_irq = false;

		cond_resched();
		err = rtk_bench_ce_gcm(ce_tfm, ce_req, aux, aad_tls12,
				       sizeof(aad_tls12), iv, src, ref,
				       ref_tag, sz, &ce_kbps);
		if (err)
			break;

		cond_resched();
		err = rtk_bench_hw_gcm(rdev, key, iv, aad_tls12,
				       sizeof(aad_tls12), src, src_dma,
				       dst, dst_dma, ref, ref_tag, sz,
				       true, &poll_kbps, &v_poll);
		if (err)
			break;

		cond_resched();
		if (rdev->irq > 0) {
			err = rtk_bench_hw_gcm(rdev, key, iv, aad_tls12,
					       sizeof(aad_tls12), src, src_dma,
					       dst, dst_dma, ref, ref_tag, sz,
					       false, &irq_kbps, &v_irq);
			if (err)
				break;
		} else {
			v_irq = true;
		}

		rdev->bench[i] = (struct rtk_bench_row){
			.size = sz,
			.hw_poll_kbps = poll_kbps,
			.hw_irq_kbps = irq_kbps,
			.cpu_ce_kbps = ce_kbps,
			.verified = v_poll && v_irq,
		};
	}

	rdev->bench_clk_mhz = rdev->clk ? clk_get_rate(rdev->clk) / 1000000UL : 0;
	rdev->bench_valid = !err;

out:
	WRITE_ONCE(use_irq, saved_use_irq);
	if (!saved_use_irq && rdev->irq > 0) {
		writel(RTK_IRQ_MASK_ALL, rdev->base + RTK_REG_IRQ_CTRL);
		synchronize_irq(rdev->irq);
	}
	rtk_hw_init(rdev);
	if (dst_mapped)
		dma_unmap_single(rdev->dev, dst_dma, SZ_64K, DMA_FROM_DEVICE);
	if (src_mapped)
		dma_unmap_single(rdev->dev, src_dma, SZ_64K, DMA_TO_DEVICE);
	kfree(aux);
	kfree(ref);
	kfree(dst);
	kfree(src);
	aead_request_free(ce_req);
	if (!IS_ERR_OR_NULL(ce_tfm))
		crypto_free_aead(ce_tfm);
	return err;
}

/* -------------------------------------------------------------------------
 * debugfs control & telemetry (/sys/kernel/debug/rtk_taurus_crypto)
 * ------------------------------------------------------------------------- */
static const char *rtk_crypto_mode_name(unsigned int mode)
{
	switch (mode) {
	case RTK_CRYPTO_MODE_CPU:
		return "cpu";
	case RTK_CRYPTO_MODE_HYBRID:
		return "hybrid";
	case RTK_CRYPTO_MODE_HW:
		return "hw";
	default:
		return "unknown";
	}
}

static int rtk_crypto_dbg_show(struct seq_file *s, void *unused)
{
	struct rtk_crypto_dev *rdev = s->private;
	unsigned long clk_hz = rdev->clk ? clk_get_rate(rdev->clk) : 0;
	unsigned int i;

	seq_printf(s,
		   "rev=0x%08x clk_hz=%lu clk_mhz=%lu key_slots=%u pe_owned=%u zero_copy=%u use_irq=%u prio=%d\n",
		   rdev->rev, clk_hz, clk_hz / 1000000UL,
		   rdev->hw_key_slots, READ_ONCE(rdev->pe_owned),
		   READ_ONCE(zero_copy), READ_ONCE(use_irq) && rdev->irq > 0,
		   prio);
	seq_printf(s,
		   "mode=%s min_hw_bytes=%u max_hw_queue=%u inflight=%d\n",
		   rtk_crypto_mode_name(READ_ONCE(rdev->offload_mode)),
		   READ_ONCE(rdev->min_hw_bytes),
		   READ_ONCE(rdev->max_hw_queue),
		   atomic_read(&rdev->inflight));
	seq_printf(s,
		   "ops_cbc=%lld ops_gcm=%lld ops_sg=%lld ops_bounce=%lld ops_pe_fallback=%lld ops_small_cpu=%lld ops_overflow_cpu=%lld ops_cpu_bypass=%lld\n",
		   (long long)atomic64_read(&rdev->ops_cbc),
		   (long long)atomic64_read(&rdev->ops_gcm),
		   (long long)atomic64_read(&rdev->ops_sg),
		   (long long)atomic64_read(&rdev->ops_bounce),
		   (long long)atomic64_read(&rdev->ops_pe_fallback),
		   (long long)atomic64_read(&rdev->ops_small_cpu),
		   (long long)atomic64_read(&rdev->ops_overflow_cpu),
		   (long long)atomic64_read(&rdev->ops_cpu_bypass));
	seq_printf(s, "kat=%s kat_us=%u\n",
		   rdev->last_kat_ok ? "pass" : "fail", rdev->last_kat_us);
	if (rdev->bench_valid) {
		seq_printf(s, "bench_clk_mhz=%lu tls13_16385=%s\n",
			   rdev->bench_clk_mhz,
			   rdev->bench_tls13_ok ? "pass" : "fail");
		for (i = 0; i < RTK_BENCH_SIZES; i++) {
			const struct rtk_bench_row *b = &rdev->bench[i];

			seq_printf(s,
				   "bench size=%u hw_poll_kbps=%u hw_irq_kbps=%u cpu_ce_kbps=%u ok=%u\n",
				   b->size, b->hw_poll_kbps, b->hw_irq_kbps,
				   b->cpu_ce_kbps, b->verified);
		}
	}
	return 0;
}

static ssize_t rtk_crypto_dbg_write(struct file *file, const char __user *ubuf,
				    size_t count, loff_t *ppos)
{
	struct seq_file *s = file->private_data;
	struct rtk_crypto_dev *rdev = s->private;
	char buf[64], *cur, *cmd, *arg;
	unsigned int val;
	int ret;

	if (!count || count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';

	cur = buf;
	cmd = strsep(&cur, " \t\r\n");
	if (!cmd || !*cmd)
		return -EINVAL;

	if (!strcmp(cmd, "clock")) {
		arg = strsep(&cur, " \t\r\n");
		if (!arg || kstrtouint(arg, 0, &val))
			return -EINVAL;
		ret = rtk_crypto_set_clock_mhz(rdev, val);
	} else if (!strcmp(cmd, "kat")) {
		flush_work(&rdev->work);
		mutex_lock(&rdev->hw_lock);
		if (rdev->pe_owned)
			ret = -EBUSY;
		else
			ret = rtk_crypto_run_kat_locked(rdev, 10);
		mutex_unlock(&rdev->hw_lock);
	} else if (!strcmp(cmd, "bench")) {
		flush_work(&rdev->work);
		mutex_lock(&rdev->hw_lock);
		if (rdev->pe_owned)
			ret = -EBUSY;
		else
			ret = rtk_crypto_run_bench_locked(rdev);
		mutex_unlock(&rdev->hw_lock);
	} else if (!strcmp(cmd, "mode")) {
		arg = strsep(&cur, " \t\r\n");
		if (!arg)
			return -EINVAL;
		if (!strcmp(arg, "cpu"))
			WRITE_ONCE(rdev->offload_mode, RTK_CRYPTO_MODE_CPU);
		else if (!strcmp(arg, "hybrid"))
			WRITE_ONCE(rdev->offload_mode, RTK_CRYPTO_MODE_HYBRID);
		else if (!strcmp(arg, "hw"))
			WRITE_ONCE(rdev->offload_mode, RTK_CRYPTO_MODE_HW);
		else
			return -EINVAL;
		ret = 0;
	} else if (!strcmp(cmd, "min_bytes")) {
		arg = strsep(&cur, " \t\r\n");
		if (!arg || kstrtouint(arg, 0, &val) || val > RTK_MAX_HW_TOTAL)
			return -EINVAL;
		WRITE_ONCE(rdev->min_hw_bytes, val);
		ret = 0;
	} else if (!strcmp(cmd, "max_queue")) {
		arg = strsep(&cur, " \t\r\n");
		if (!arg || kstrtouint(arg, 0, &val) || val < 1 ||
		    val > RTK_MAX_HW_QUEUE_CAP)
			return -EINVAL;
		WRITE_ONCE(rdev->max_hw_queue, val);
		ret = 0;
	} else if (!strcmp(cmd, "irq")) {
		arg = strsep(&cur, " \t\r\n");
		if (!arg || kstrtouint(arg, 0, &val) || val > 1)
			return -EINVAL;
		flush_work(&rdev->work);
		mutex_lock(&rdev->hw_lock);
		ret = rtk_crypto_set_use_irq_locked(rdev, !!val);
		mutex_unlock(&rdev->hw_lock);
	} else if (!strcmp(cmd, "zero_copy")) {
		arg = strsep(&cur, " \t\r\n");
		if (!arg || kstrtouint(arg, 0, &val) || val > 1)
			return -EINVAL;
		WRITE_ONCE(zero_copy, !!val);
		ret = 0;
	} else if (!strcmp(cmd, "reset_stats")) {
		atomic64_set(&rdev->ops_cbc, 0);
		atomic64_set(&rdev->ops_gcm, 0);
		atomic64_set(&rdev->ops_sg, 0);
		atomic64_set(&rdev->ops_bounce, 0);
		atomic64_set(&rdev->ops_pe_fallback, 0);
		atomic64_set(&rdev->ops_small_cpu, 0);
		atomic64_set(&rdev->ops_overflow_cpu, 0);
		atomic64_set(&rdev->ops_cpu_bypass, 0);
		ret = 0;
	} else {
		return -EINVAL;
	}

	return ret ? ret : (ssize_t)count;
}

static int rtk_crypto_dbg_open(struct inode *inode, struct file *file)
{
	return single_open(file, rtk_crypto_dbg_show, inode->i_private);
}

static const struct file_operations rtk_crypto_dbg_fops = {
	.owner = THIS_MODULE,
	.open = rtk_crypto_dbg_open,
	.read = seq_read,
	.write = rtk_crypto_dbg_write,
	.llseek = seq_lseek,
	.release = single_release,
};

static void rtk_init_algs(struct rtk_crypto_dev *rdev)
{
	struct skcipher_alg *sk = &rdev->skcipher.alg;
	struct aead_alg *gcm = &rdev->aead[0].alg;
	struct aead_alg *rfc = &rdev->aead[1].alg;

	rdev->skcipher.rdev = rdev;
	strscpy(sk->base.cra_name, "cbc(aes)", sizeof(sk->base.cra_name));
	strscpy(sk->base.cra_driver_name, "rtk-cbc-aes",
		sizeof(sk->base.cra_driver_name));
	sk->base.cra_priority = prio;
	sk->base.cra_flags = CRYPTO_ALG_ASYNC | CRYPTO_ALG_NEED_FALLBACK |
			     CRYPTO_ALG_KERN_DRIVER_ONLY;
	sk->base.cra_blocksize = AES_BLOCK_SIZE;
	sk->base.cra_ctxsize = sizeof(struct rtk_cipher_ctx);
	sk->base.cra_module = THIS_MODULE;
	sk->min_keysize = AES_MIN_KEY_SIZE;
	sk->max_keysize = AES_MAX_KEY_SIZE;
	sk->ivsize = AES_BLOCK_SIZE;
	sk->setkey = rtk_cbc_setkey;
	sk->encrypt = rtk_cbc_encrypt;
	sk->decrypt = rtk_cbc_decrypt;
	sk->init = rtk_cbc_init_tfm;
	sk->exit = rtk_cbc_exit_tfm;

	rdev->aead[0].rdev = rdev;
	rdev->aead[0].is_rfc4106 = false;
	strscpy(gcm->base.cra_name, "gcm(aes)", sizeof(gcm->base.cra_name));
	strscpy(gcm->base.cra_driver_name, "rtk-gcm-aes",
		sizeof(gcm->base.cra_driver_name));
	gcm->base.cra_priority = prio;
	gcm->base.cra_flags = CRYPTO_ALG_ASYNC | CRYPTO_ALG_NEED_FALLBACK |
			      CRYPTO_ALG_KERN_DRIVER_ONLY;
	gcm->base.cra_blocksize = 1;
	gcm->base.cra_ctxsize = sizeof(struct rtk_aead_ctx);
	gcm->base.cra_module = THIS_MODULE;
	gcm->ivsize = GCM_AES_IV_SIZE;
	gcm->maxauthsize = AES_BLOCK_SIZE;
	gcm->setkey = rtk_aead_setkey;
	gcm->setauthsize = rtk_aead_setauthsize;
	gcm->encrypt = rtk_aead_encrypt;
	gcm->decrypt = rtk_aead_decrypt;
	gcm->init = rtk_aead_init_tfm;
	gcm->exit = rtk_aead_exit_tfm;

	rdev->aead[1].rdev = rdev;
	rdev->aead[1].is_rfc4106 = true;
	strscpy(rfc->base.cra_name, "rfc4106(gcm(aes))",
		sizeof(rfc->base.cra_name));
	strscpy(rfc->base.cra_driver_name, "rtk-rfc4106-gcm-aes",
		sizeof(rfc->base.cra_driver_name));
	rfc->base.cra_priority = prio;
	rfc->base.cra_flags = CRYPTO_ALG_ASYNC | CRYPTO_ALG_NEED_FALLBACK |
			      CRYPTO_ALG_KERN_DRIVER_ONLY;
	rfc->base.cra_blocksize = 1;
	rfc->base.cra_ctxsize = sizeof(struct rtk_aead_ctx);
	rfc->base.cra_module = THIS_MODULE;
	rfc->ivsize = 8;
	rfc->maxauthsize = AES_BLOCK_SIZE;
	rfc->setkey = rtk_aead_setkey;
	rfc->setauthsize = rtk_aead_setauthsize;
	rfc->encrypt = rtk_aead_encrypt;
	rfc->decrypt = rtk_aead_decrypt;
	rfc->init = rtk_aead_init_tfm;
	rfc->exit = rtk_aead_exit_tfm;
}

static int rtk_crypto_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct rtk_crypto_dev *rdev;
	struct resource *res;
	u32 rev;
	int ret;

	rdev = devm_kzalloc(dev, sizeof(*rdev), GFP_KERNEL);
	if (!rdev)
		return -ENOMEM;

	rdev->dev = dev;
	rdev->offload_mode = RTK_CRYPTO_MODE_HYBRID;
	rdev->min_hw_bytes = RTK_MIN_HW_BYTES_DEFAULT;
	rdev->max_hw_queue = RTK_MAX_HW_QUEUE_DEFAULT;
	atomic_set(&rdev->inflight, 0);
	platform_set_drvdata(pdev, rdev);
	mutex_init(&rdev->hw_lock);
	spin_lock_init(&rdev->q_lock);
	init_completion(&rdev->done);
	crypto_init_queue(&rdev->queue, RTK_QUEUE_LEN);
	INIT_WORK(&rdev->work, rtk_crypto_work_handler);

	rdev->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(rdev->base))
		return PTR_ERR(rdev->base);

	res = platform_get_resource(pdev, IORESOURCE_MEM, 1);
	if (res) {
		rdev->protect = devm_ioremap_resource(dev, res);
		if (IS_ERR(rdev->protect))
			return PTR_ERR(rdev->protect);
	}

	rdev->clk = devm_clk_get_optional_enabled(dev, NULL);
	if (IS_ERR(rdev->clk))
		return PTR_ERR(rdev->clk);

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	rdev->dma_cpu = dmam_alloc_coherent(dev, RTK_DMA_BUF_SZ, &rdev->dma_bus,
					    GFP_KERNEL);
	if (!rdev->dma_cpu)
		return -ENOMEM;

	rdev->cmd = rdev->dma_cpu + RTK_OFF_CMD;
	rdev->cmd_dma = rdev->dma_bus + RTK_OFF_CMD;
	rdev->key = rdev->dma_cpu + RTK_OFF_KEY;
	rdev->key_dma = rdev->dma_bus + RTK_OFF_KEY;
	rdev->iv = rdev->dma_cpu + RTK_OFF_IV;
	rdev->iv_dma = rdev->dma_bus + RTK_OFF_IV;
	rdev->aad = rdev->dma_cpu + RTK_OFF_AAD;
	rdev->aad_dma = rdev->dma_bus + RTK_OFF_AAD;
	rdev->icv = rdev->dma_cpu + RTK_OFF_ICV;
	rdev->icv_dma = rdev->dma_bus + RTK_OFF_ICV;
	rdev->zero = rdev->dma_cpu + RTK_OFF_ZERO;
	rdev->zero_dma = rdev->dma_bus + RTK_OFF_ZERO;
	rdev->src = rdev->dma_cpu + RTK_OFF_SRC;
	rdev->src_dma = rdev->dma_bus + RTK_OFF_SRC;
	rdev->dst = rdev->dma_cpu + RTK_OFF_DST;
	rdev->dst_dma = rdev->dma_bus + RTK_OFF_DST;

	rdev->irq = 0;
	rtk_hw_init_mode(rdev, false);
	rev = readl(rdev->base + RTK_REG_REV);
	if (!rev || rev == 0xffffffffU)
		return -ENODEV;
	rdev->rev = rev;
	rdev->hw_key_slots = rtk_probe_key_slots(rdev);

	rdev->irq = platform_get_irq_optional(pdev, 0);
	if (rdev->irq > 0) {
		ret = devm_request_irq(dev, rdev->irq, rtk_crypto_isr, 0,
				       dev_name(dev), rdev);
		if (ret)
			return ret;
		if (READ_ONCE(use_irq))
			writel(RTK_IRQ_UNMASK_ALL,
			       rdev->base + RTK_REG_IRQ_CTRL);
	}

	/* Run initial 1x KAT to verify engine health at boot rate */
	mutex_lock(&rdev->hw_lock);
	ret = rtk_crypto_run_kat_locked(rdev, 1);
	mutex_unlock(&rdev->hw_lock);
	if (ret) {
		dev_err(dev,
			"initial crypto KAT failed (%d), aborting registration\n",
			ret);
		goto err_irq;
	}

	rdev->wq = alloc_ordered_workqueue("%s", WQ_MEM_RECLAIM,
					   dev_name(dev));
	if (!rdev->wq) {
		ret = -ENOMEM;
		goto err_irq;
	}

	rtk_init_algs(rdev);

	ret = crypto_register_skcipher(&rdev->skcipher.alg);
	if (ret)
		goto err_wq;

	ret = crypto_register_aead(&rdev->aead[0].alg);
	if (ret)
		goto err_sk;

	ret = crypto_register_aead(&rdev->aead[1].alg);
	if (ret)
		goto err_gcm;

	WRITE_ONCE(rdev->ready, true);

	mutex_lock(&rtk_crypto_global_lock);
	mutex_lock(&rdev->hw_lock);
	rtk_crypto_gdev = rdev;
	if (rdev->irq > 0)
		writel(READ_ONCE(use_irq) ? RTK_IRQ_UNMASK_ALL : RTK_IRQ_MASK_ALL,
		       rdev->base + RTK_REG_IRQ_CTRL);
	mutex_unlock(&rdev->hw_lock);
	mutex_unlock(&rtk_crypto_global_lock);

	rdev->debugfs = debugfs_create_file("rtk_taurus_crypto", 0600, NULL,
					    rdev, &rtk_crypto_dbg_fops);

	dev_info(dev,
		 "Realtek Taurus crypto rev 0x%08x (clk=%luMHz, prio=%d, mode=%s, min=%uB, q=%u, slots=%u, irq=%d, sg=%u, kat=%s)\n",
		 rev,
		 rdev->clk ? clk_get_rate(rdev->clk) / 1000000UL : 0,
		 prio, rtk_crypto_mode_name(rdev->offload_mode),
		 rdev->min_hw_bytes, rdev->max_hw_queue,
		 rdev->hw_key_slots, rdev->irq, zero_copy,
		 rdev->last_kat_ok ? "pass" : "fail");
	return 0;

err_gcm:
	crypto_unregister_aead(&rdev->aead[0].alg);
err_sk:
	crypto_unregister_skcipher(&rdev->skcipher.alg);
err_wq:
	destroy_workqueue(rdev->wq);
err_irq:
	writel(RTK_IRQ_MASK_ALL, rdev->base + RTK_REG_IRQ_CTRL);
	if (rdev->irq > 0)
		devm_free_irq(dev, rdev->irq, rdev);
	return ret;
}

static void rtk_crypto_remove(struct platform_device *pdev)
{
	struct rtk_crypto_dev *rdev = platform_get_drvdata(pdev);
	int i;

	debugfs_remove(rdev->debugfs);

	mutex_lock(&rtk_crypto_global_lock);
	if (rtk_crypto_gdev == rdev)
		rtk_crypto_gdev = NULL;
	mutex_unlock(&rtk_crypto_global_lock);

	crypto_unregister_aead(&rdev->aead[1].alg);
	crypto_unregister_aead(&rdev->aead[0].alg);
	crypto_unregister_skcipher(&rdev->skcipher.alg);

	flush_work(&rdev->work);
	destroy_workqueue(rdev->wq);

	mutex_lock(&rdev->hw_lock);
	if (!rdev->pe_owned)
		writel(RTK_IRQ_MASK_ALL, rdev->base + RTK_REG_IRQ_CTRL);
	mutex_unlock(&rdev->hw_lock);

	if (rdev->irq > 0)
		devm_free_irq(rdev->dev, rdev->irq, rdev);

	mutex_lock(&rdev->hw_lock);
	if (!rdev->pe_owned) {
		for (i = 0; i < 8; i++)
			writel(0, rdev->base + RTK_REG_KEY_SLOT(0) + i * 4);
	} else {
		dev_warn(rdev->dev,
			 "removing crypto driver while PE owns engine; skipping HW reset/wipe\n");
	}
	mutex_unlock(&rdev->hw_lock);

	memzero_explicit(rdev->active_key, sizeof(rdev->active_key));
	memzero_explicit(rdev->dma_cpu, RTK_DMA_BUF_SZ);
}

static const struct of_device_id rtk_crypto_of_match[] = {
	{ .compatible = "realtek,taurus-crypto" },
	{ }
};
MODULE_DEVICE_TABLE(of, rtk_crypto_of_match);

static const struct platform_device_id rtk_crypto_id_table[] = {
	{ RTK_CRYPTO_DRV_NAME, 0 },
	{ }
};
MODULE_DEVICE_TABLE(platform, rtk_crypto_id_table);

static struct platform_driver rtk_crypto_driver = {
	.probe = rtk_crypto_probe,
	.remove = rtk_crypto_remove,
	.id_table = rtk_crypto_id_table,
	.driver = {
		.name = RTK_CRYPTO_DRV_NAME,
		.of_match_table = rtk_crypto_of_match,
	},
};
module_platform_driver(rtk_crypto_driver);

MODULE_DESCRIPTION("Realtek Taurus hardware crypto engine driver");
MODULE_AUTHOR("PT1500 OpenWrt Contributors");
MODULE_LICENSE("GPL");
