// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Broadcom BCM685xx Shared XRDP Offload / PON / PMC Dispatch Layer.
 *
 * Allows CONFIG_BCM6856_XRDP (BCM68560 B1 / TEWA-1108V) and
 * CONFIG_BCM6858_XRDP (BCM68580 B0 / Sony NSD-G3000T) to coexist cleanly
 * in a single kernel image with zero duplicate symbols while preserving
 * 100% source and ABI compatibility for all <linux/bcm6856_xrdp_offload.h>
 * callers (bcm6856_natc.ko, bcm6856_pon.ko, bcm6856_sys.ko).
 */

#include <linux/bcm6856_xrdp_offload.h>
#include <linux/errno.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>

static DEFINE_MUTEX(bcm685xx_core_lock);
static const struct bcm685xx_xrdp_backend_ops __rcu *g_xrdp_backend;
static const struct bcm6858_pmc_ops __rcu *g_pmc_ops;

static const struct bcm685xx_xrdp_backend_ops *bcm685xx_backend_get(void)
{
	const struct bcm685xx_xrdp_backend_ops *ops;

	rcu_read_lock();
	ops = rcu_dereference(g_xrdp_backend);
	if (ops && ops->owner && !try_module_get(ops->owner))
		ops = NULL;
	rcu_read_unlock();
	return ops;
}

static void bcm685xx_backend_put(const struct bcm685xx_xrdp_backend_ops *ops)
{
	if (ops && ops->owner)
		module_put(ops->owner);
}

static const struct bcm6858_pmc_ops *bcm6858_pmc_get(void)
{
	const struct bcm6858_pmc_ops *ops;

	rcu_read_lock();
	ops = rcu_dereference(g_pmc_ops);
	if (ops && ops->owner && !try_module_get(ops->owner))
		ops = NULL;
	rcu_read_unlock();
	return ops;
}

static void bcm6858_pmc_put(const struct bcm6858_pmc_ops *ops)
{
	if (ops && ops->owner)
		module_put(ops->owner);
}

int bcm685xx_xrdp_register_backend(const struct bcm685xx_xrdp_backend_ops *ops)
{
	const struct bcm685xx_xrdp_backend_ops *cur;
	int ret = 0;

	if (!ops)
		return -EINVAL;

	mutex_lock(&bcm685xx_core_lock);
	cur = rcu_dereference_protected(g_xrdp_backend,
					lockdep_is_held(&bcm685xx_core_lock));
	if (cur && cur != ops)
		ret = -EBUSY;
	else
		rcu_assign_pointer(g_xrdp_backend, ops);
	mutex_unlock(&bcm685xx_core_lock);

	if (!ret)
		pr_info("bcm685xx_xrdp_core: active backend '%s'\n",
			ops->name ? ops->name : "unknown");
	return ret;
}
EXPORT_SYMBOL_GPL(bcm685xx_xrdp_register_backend);

void bcm685xx_xrdp_unregister_backend(const struct bcm685xx_xrdp_backend_ops *ops)
{
	const struct bcm685xx_xrdp_backend_ops *cur;
	bool removed = false;

	mutex_lock(&bcm685xx_core_lock);
	cur = rcu_dereference_protected(g_xrdp_backend,
					lockdep_is_held(&bcm685xx_core_lock));
	if (cur == ops) {
		RCU_INIT_POINTER(g_xrdp_backend, NULL);
		removed = true;
	}
	mutex_unlock(&bcm685xx_core_lock);

	if (removed)
		synchronize_rcu();
}
EXPORT_SYMBOL_GPL(bcm685xx_xrdp_unregister_backend);

int bcm6858_register_pmc_ops(const struct bcm6858_pmc_ops *ops)
{
	const struct bcm6858_pmc_ops *cur;
	int ret = 0;

	if (!ops)
		return -EINVAL;

	mutex_lock(&bcm685xx_core_lock);
	cur = rcu_dereference_protected(g_pmc_ops,
					lockdep_is_held(&bcm685xx_core_lock));
	if (cur && cur != ops)
		ret = -EBUSY;
	else
		rcu_assign_pointer(g_pmc_ops, ops);
	mutex_unlock(&bcm685xx_core_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6858_register_pmc_ops);

void bcm6858_unregister_pmc_ops(const struct bcm6858_pmc_ops *ops)
{
	const struct bcm6858_pmc_ops *cur;
	bool removed = false;

	mutex_lock(&bcm685xx_core_lock);
	cur = rcu_dereference_protected(g_pmc_ops,
					lockdep_is_held(&bcm685xx_core_lock));
	if (cur == ops) {
		RCU_INIT_POINTER(g_pmc_ops, NULL);
		removed = true;
	}
	mutex_unlock(&bcm685xx_core_lock);

	if (removed)
		synchronize_rcu();
}
EXPORT_SYMBOL_GPL(bcm6858_unregister_pmc_ops);

/* -------------------------------------------------------------------------
 * Offload / Runner / TCAM / Pinmux / BPCM dispatch stubs
 * ------------------------------------------------------------------------- */

int bcm6856_xrdp_register_offload(const struct bcm6856_rnr_offload_ops *ops)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();
	int ret = -ENODEV;

	if (b && b->register_offload)
		ret = b->register_offload(ops);
	bcm685xx_backend_put(b);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_register_offload);

void bcm6856_xrdp_unregister_offload(const struct bcm6856_rnr_offload_ops *ops)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();

	if (b && b->unregister_offload)
		b->unregister_offload(ops);
	bcm685xx_backend_put(b);
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_unregister_offload);

void bcm6856_xrdp_set_policer_mask(u32 mask)
{
	const struct bcm685xx_xrdp_backend_ops *b;

	rcu_read_lock();
	b = rcu_dereference(g_xrdp_backend);
	if (b && b->set_policer_mask)
		b->set_policer_mask(mask);
	rcu_read_unlock();
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_set_policer_mask);

int bcm6856_xrdp_netdev_port_id(struct net_device *ndev, u8 *port_id)
{
	const struct bcm685xx_xrdp_backend_ops *b;
	int ret = -ENODEV;

	rcu_read_lock();
	b = rcu_dereference(g_xrdp_backend);
	if (b && b->netdev_port_id)
		ret = b->netdev_port_id(ndev, port_id);
	rcu_read_unlock();
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_netdev_port_id);

int bcm6856_xrdp_alloc_smac_idx(const u8 *mac, u8 *idx_out)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();
	int ret = -ENODEV;

	if (b && b->alloc_smac_idx)
		ret = b->alloc_smac_idx(mac, idx_out);
	bcm685xx_backend_put(b);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_alloc_smac_idx);

void bcm6856_xrdp_free_smac_idx(u8 idx)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();

	if (b && b->free_smac_idx)
		b->free_smac_idx(idx);
	bcm685xx_backend_put(b);
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_free_smac_idx);

int bcm6856_xrdp_alloc_encap_idx(u16 vlan_id, u16 pppoe_sid, u8 *idx_out)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();
	int ret = -ENODEV;

	if (b && b->alloc_encap_idx)
		ret = b->alloc_encap_idx(vlan_id, pppoe_sid, idx_out);
	bcm685xx_backend_put(b);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_alloc_encap_idx);

void bcm6856_xrdp_free_encap_idx(u8 idx)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();

	if (b && b->free_encap_idx)
		b->free_encap_idx(idx);
	bcm685xx_backend_put(b);
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_free_encap_idx);

int bcm6856_xrdp_set_fastpath(bool enable)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();
	int ret = -ENODEV;

	if (b && b->set_fastpath)
		ret = b->set_fastpath(enable);
	bcm685xx_backend_put(b);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_set_fastpath);

phys_addr_t bcm6856_xrdp_get_fpm_phys(void)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();
	phys_addr_t phys = 0;

	if (b && b->get_fpm_phys)
		phys = b->get_fpm_phys();
	bcm685xx_backend_put(b);
	return phys;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_get_fpm_phys);

int bcm6856_xrdp_bpcm_read(u32 dev, u32 word, u32 *out)
{
	const struct bcm685xx_xrdp_backend_ops *b;
	const struct bcm6858_pmc_ops *p;
	int ret = -ENODEV;

	rcu_read_lock();
	b = rcu_dereference(g_xrdp_backend);
	if (b && b->bpcm_read) {
		ret = b->bpcm_read(dev, word, out);
	} else {
		p = rcu_dereference(g_pmc_ops);
		if (p && p->bpcm_read)
			ret = p->bpcm_read(dev, word, out);
	}
	rcu_read_unlock();
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_bpcm_read);

int bcm6856_xrdp_bpcm_write(u32 dev, u32 word, u32 value)
{
	const struct bcm685xx_xrdp_backend_ops *b;
	const struct bcm6858_pmc_ops *p;
	int ret = -ENODEV;

	rcu_read_lock();
	b = rcu_dereference(g_xrdp_backend);
	if (b && b->bpcm_write) {
		ret = b->bpcm_write(dev, word, value);
	} else {
		p = rcu_dereference(g_pmc_ops);
		if (p && p->bpcm_write)
			ret = p->bpcm_write(dev, word, value);
	}
	rcu_read_unlock();
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_bpcm_write);

bool bcm6856_xrdp_rnr_is_powered(int core)
{
	const struct bcm685xx_xrdp_backend_ops *b;
	bool ret = false;

	rcu_read_lock();
	b = rcu_dereference(g_xrdp_backend);
	if (b && b->rnr_is_powered)
		ret = b->rnr_is_powered(core);
	rcu_read_unlock();
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_rnr_is_powered);

int bcm6856_xrdp_set_pinmux(u32 pin, u32 func)
{
	const struct bcm685xx_xrdp_backend_ops *b;
	const struct bcm6858_pmc_ops *p;
	int ret = -ENODEV;

	rcu_read_lock();
	b = rcu_dereference(g_xrdp_backend);
	if (b && b->set_pinmux) {
		ret = b->set_pinmux(pin, func);
	} else {
		p = rcu_dereference(g_pmc_ops);
		if (p && p->set_pinmux)
			ret = p->set_pinmux(pin, func);
	}
	rcu_read_unlock();
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_set_pinmux);

void bcm6856_xrdp_set_dispatch_mask(u32 mask)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();

	if (b && b->set_dispatch_mask)
		b->set_dispatch_mask(mask);
	bcm685xx_backend_put(b);
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_set_dispatch_mask);

int bcm6856_xrdp_set_tx_core(bool enable, void __iomem *c1_mem,
			     void __iomem *c1_wakeup)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();
	int ret = -ENODEV;

	if (b)
		ret = b->set_tx_core ? b->set_tx_core(enable, c1_mem, c1_wakeup)
				     : -EOPNOTSUPP;
	bcm685xx_backend_put(b);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_set_tx_core);

void bcm6856_xrdp_reclaim_tx_core(void __iomem *c1_mem)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();

	if (b && b->reclaim_tx_core)
		b->reclaim_tx_core(c1_mem);
	bcm685xx_backend_put(b);
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_reclaim_tx_core);

int bcm6856_xrdp_set_rx_dma_core(bool enable, void __iomem *c3_mem,
				 struct device *dma_dev, void *ddr_va,
				 dma_addr_t ddr_pa)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();
	int ret = -ENODEV;

	if (b)
		ret = b->set_rx_dma_core ?
		      b->set_rx_dma_core(enable, c3_mem, dma_dev, ddr_va, ddr_pa) :
		      -EOPNOTSUPP;
	bcm685xx_backend_put(b);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_set_rx_dma_core);

int bcm6856_xrdp_set_rx_rss_core(bool enable, void __iomem *c7_mem,
				 struct device *dma_dev, void *ddr_va,
				 dma_addr_t ddr_pa)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();
	int ret = -ENODEV;

	if (b)
		ret = b->set_rx_rss_core ?
		      b->set_rx_rss_core(enable, c7_mem, dma_dev, ddr_va, ddr_pa) :
		      -EOPNOTSUPP;
	bcm685xx_backend_put(b);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_set_rx_rss_core);

void bcm6856_xrdp_set_dpi_core(bool enable, void __iomem *c2_mem,
			       void __iomem *c2_wakeup,
			       void *ddr_va, dma_addr_t ddr_pa)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();

	if (b && b->set_dpi_core)
		b->set_dpi_core(enable, c2_mem, c2_wakeup, ddr_va, ddr_pa);
	bcm685xx_backend_put(b);
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_set_dpi_core);

int bcm6856_xrdp_set_fdb_core(bool enable, void __iomem *c4_mem,
			      void __iomem *c4_wakeup)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();
	int ret = -ENODEV;

	if (b)
		ret = b->set_fdb_core ? b->set_fdb_core(enable, c4_mem, c4_wakeup)
				      : -EOPNOTSUPP;
	bcm685xx_backend_put(b);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_set_fdb_core);

int bcm6856_xrdp_alloc_pktgen_buf(u32 port_id, u32 len, u32 *fpm_idx_out,
				  void **va_out)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();
	int ret = -ENODEV;

	if (b && b->alloc_pktgen_buf)
		ret = b->alloc_pktgen_buf(port_id, len, fpm_idx_out, va_out);
	bcm685xx_backend_put(b);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_alloc_pktgen_buf);

void bcm6856_xrdp_free_pktgen_buf(u32 fpm_idx, u32 len)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();

	if (b && b->free_pktgen_buf)
		b->free_pktgen_buf(fpm_idx, len);
	bcm685xx_backend_put(b);
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_free_pktgen_buf);

u32 bcm6856_xrdp_read_umac_tx_pkts(u32 port_id)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();
	u32 val = 0;

	if (b && b->read_umac_tx_pkts)
		val = b->read_umac_tx_pkts(port_id);
	bcm685xx_backend_put(b);
	return val;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_read_umac_tx_pkts);

void bcm6856_xrdp_sync_host_tx_cnt(u8 out_cnt[7])
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();

	if (b && b->sync_host_tx_cnt)
		b->sync_host_tx_cnt(out_cnt);
	bcm685xx_backend_put(b);
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_sync_host_tx_cnt);

void bcm6856_xrdp_pktgen_tx_quiesce(bool quiesce)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();

	if (b && b->pktgen_tx_quiesce)
		b->pktgen_tx_quiesce(quiesce);
	bcm685xx_backend_put(b);
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_pktgen_tx_quiesce);

void bcm6856_xrdp_resync_host_tx_cnt(u8 out_cnt[7])
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();

	if (b && b->resync_host_tx_cnt)
		b->resync_host_tx_cnt(out_cnt);
	bcm685xx_backend_put(b);
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_resync_host_tx_cnt);

void bcm6856_xrdp_set_tcam_enabled(bool enable)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();

	if (b && b->set_tcam_enabled)
		b->set_tcam_enabled(enable);
	bcm685xx_backend_put(b);
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_set_tcam_enabled);

void bcm6856_xrdp_get_tcam_stats(u32 *hits, u32 *drops, u32 *bypass,
				 u32 *direct, u32 *qos)
{
	const struct bcm685xx_xrdp_backend_ops *b;

	rcu_read_lock();
	b = rcu_dereference(g_xrdp_backend);
	if (b && b->get_tcam_stats) {
		b->get_tcam_stats(hits, drops, bypass, direct, qos);
	} else {
		if (hits)
			*hits = 0;
		if (drops)
			*drops = 0;
		if (bypass)
			*bypass = 0;
		if (direct)
			*direct = 0;
		if (qos)
			*qos = 0;
	}
	rcu_read_unlock();
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_get_tcam_stats);

u32 bcm6856_xrdp_get_tcam_rule_hits(u16 slot)
{
	const struct bcm685xx_xrdp_backend_ops *b;
	u32 val = 0;

	rcu_read_lock();
	b = rcu_dereference(g_xrdp_backend);
	if (b && b->get_tcam_rule_hits)
		val = b->get_tcam_rule_hits(slot);
	rcu_read_unlock();
	return val;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_get_tcam_rule_hits);

void bcm6856_xrdp_clear_tcam_rule_hits(u16 slot, bool all)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();

	if (b && b->clear_tcam_rule_hits)
		b->clear_tcam_rule_hits(slot, all);
	bcm685xx_backend_put(b);
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_clear_tcam_rule_hits);

/* -------------------------------------------------------------------------
 * PON WAN dispatch stubs
 * ------------------------------------------------------------------------- */

int bcm6856_xrdp_register_pon_ops(const struct bcm6856_xrdp_pon_ops *ops)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();
	int ret = -ENODEV;

	if (b && b->register_pon_ops)
		ret = b->register_pon_ops(ops);
	bcm685xx_backend_put(b);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_register_pon_ops);

void bcm6856_xrdp_unregister_pon_ops(void)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();

	if (b && b->unregister_pon_ops)
		b->unregister_pon_ops();
	bcm685xx_backend_put(b);
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_unregister_pon_ops);

int bcm6856_xrdp_pon_configure(enum bcm6856_xrdp_pon_mode mode, bool enable)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();
	int ret = -ENODEV;

	if (b && b->pon_configure)
		ret = b->pon_configure(mode, enable);
	bcm685xx_backend_put(b);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_pon_configure);

int bcm6856_xrdp_pon_set_link(bool up, u32 speed_mbps)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();
	int ret = -ENODEV;

	if (b && b->pon_set_link)
		ret = b->pon_set_link(up, speed_mbps);
	bcm685xx_backend_put(b);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_pon_set_link);

int bcm6856_xrdp_pon_cfg_flow(u8 wan_flow, u16 gem_port_id, u8 tcont_q,
			      bool is_omci, bool enc_en, bool enable)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();
	int ret = -ENODEV;

	if (b && b->pon_cfg_flow)
		ret = b->pon_cfg_flow(wan_flow, gem_port_id, tcont_q,
				      is_omci, enc_en, enable);
	bcm685xx_backend_put(b);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_pon_cfg_flow);

int bcm6856_xrdp_pon_set_default_tx(u8 wan_flow, u8 tcont_q)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();
	int ret = -ENODEV;

	if (b && b->pon_set_default_tx)
		ret = b->pon_set_default_tx(wan_flow, tcont_q);
	bcm685xx_backend_put(b);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_pon_set_default_tx);

int bcm6856_xrdp_pon_flush_tcont(u8 tcont_q)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();
	int ret = -ENODEV;

	if (b && b->pon_flush_tcont)
		ret = b->pon_flush_tcont(tcont_q);
	bcm685xx_backend_put(b);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_pon_flush_tcont);

int bcm6856_xrdp_pon_xmit_raw(const u8 *data, u32 len, u8 wan_flow, u8 tcont_q)
{
	const struct bcm685xx_xrdp_backend_ops *b;
	int ret = -ENODEV;

	rcu_read_lock();
	b = rcu_dereference(g_xrdp_backend);
	if (b && b->pon_xmit_raw)
		ret = b->pon_xmit_raw(data, len, wan_flow, tcont_q);
	rcu_read_unlock();
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_pon_xmit_raw);

int bcm6856_xrdp_pon_get_stats(u32 *bbh_rx_in, u32 *bbh_rx_err,
			       u32 *bbh_tx_pkt, u32 *bbh_tx_drop)
{
	const struct bcm685xx_xrdp_backend_ops *b;
	int ret = -ENODEV;

	rcu_read_lock();
	b = rcu_dereference(g_xrdp_backend);
	if (b && b->pon_get_stats)
		ret = b->pon_get_stats(bbh_rx_in, bbh_rx_err,
				       bbh_tx_pkt, bbh_tx_drop);
	rcu_read_unlock();
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_pon_get_stats);

int bcm6856_xrdp_pon_get_bbh_diag(u32 *tx_ddr_pd, u32 *tx_sram_pd,
				  u32 *tx_flush, u32 *rx_cong,
				  u32 *rx_nosbpm)
{
	const struct bcm685xx_xrdp_backend_ops *b;
	int ret = -ENODEV;

	rcu_read_lock();
	b = rcu_dereference(g_xrdp_backend);
	if (b && b->pon_get_bbh_diag)
		ret = b->pon_get_bbh_diag(tx_ddr_pd, tx_sram_pd, tx_flush,
					  rx_cong, rx_nosbpm);
	rcu_read_unlock();
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_pon_get_bbh_diag);

void bcm6856_xrdp_pon_add_offload_rx(u64 pkts, u64 bytes)
{
	const struct bcm685xx_xrdp_backend_ops *b;

	rcu_read_lock();
	b = rcu_dereference(g_xrdp_backend);
	if (b && b->pon_add_offload_rx)
		b->pon_add_offload_rx(pkts, bytes);
	rcu_read_unlock();
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_pon_add_offload_rx);

/* -------------------------------------------------------------------------
 * BCM68580 B0 PMC v2 DQM & UBUS4 helpers
 * ------------------------------------------------------------------------- */

int bcm6858_pmc_dqm_cmd(u32 w0, u32 w1, u32 w2, u32 w3, u32 reply[4])
{
	const struct bcm6858_pmc_ops *p;
	int ret = -EOPNOTSUPP;

	rcu_read_lock();
	p = rcu_dereference(g_pmc_ops);
	if (p && p->dqm_cmd)
		ret = p->dqm_cmd(w0, w1, w2, w3, reply);
	rcu_read_unlock();
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6858_pmc_dqm_cmd);

int bcm6858_pmc_power_on_dev(u32 dev_addr, u32 flags)
{
	const struct bcm6858_pmc_ops *p = bcm6858_pmc_get();
	int ret = -EOPNOTSUPP;

	if (p && p->power_on_dev)
		ret = p->power_on_dev(dev_addr, flags);
	bcm6858_pmc_put(p);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6858_pmc_power_on_dev);

int bcm6858_pmc_get_pvt(u32 sel, u32 island, s32 *adc_out)
{
	const struct bcm6858_pmc_ops *p;
	int ret = -EOPNOTSUPP;

	rcu_read_lock();
	p = rcu_dereference(g_pmc_ops);
	if (p && p->get_pvt)
		ret = p->get_pvt(sel, island, adc_out);
	rcu_read_unlock();
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6858_pmc_get_pvt);

int bcm6858_ubus4_init_master(u32 master_id)
{
	const struct bcm6858_pmc_ops *p = bcm6858_pmc_get();
	int ret = -EOPNOTSUPP;

	if (p && p->ubus4_init_master)
		ret = p->ubus4_init_master(master_id);
	bcm6858_pmc_put(p);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6858_ubus4_init_master);

int bcm6858_pmc_usb_power_up(void)
{
	const struct bcm6858_pmc_ops *p = bcm6858_pmc_get();
	int ret = -EOPNOTSUPP;

	if (p && p->usb_power_up)
		ret = p->usb_power_up();
	bcm6858_pmc_put(p);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6858_pmc_usb_power_up);

int bcm6858_pmc_pcie_power_up(u32 core, bool dual_lane)
{
	const struct bcm6858_pmc_ops *p = bcm6858_pmc_get();
	int ret = -EOPNOTSUPP;

	if (p && p->pcie_power_up)
		ret = p->pcie_power_up(core, dual_lane);
	bcm6858_pmc_put(p);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6858_pmc_pcie_power_up);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Broadcom BCM685xx OpenWrt Contributors");
MODULE_DESCRIPTION("Broadcom BCM685xx Shared XRDP Offload & PMC Dispatch Core");
