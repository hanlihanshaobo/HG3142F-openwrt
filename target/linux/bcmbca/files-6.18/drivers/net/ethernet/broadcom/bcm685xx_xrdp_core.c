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
static DEFINE_MUTEX(bcm6858_wfo_lock);
static const struct bcm685xx_xrdp_backend_ops __rcu *g_xrdp_backend;
static const struct bcm6858_pmc_ops __rcu *g_pmc_ops;
static const struct bcm6858_wfo_engine_ops __rcu *g_wfo_engine;
static struct bcm6858_wfo_radio_ops g_wfo_radios[BCM6858_WFO_MAX_RADIOS];
static bool g_wfo_radio_valid[BCM6858_WFO_MAX_RADIOS];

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

	if (b) {
		if (b->set_rx_rss_core)
			ret = b->set_rx_rss_core(enable, c7_mem, dma_dev, ddr_va, ddr_pa);
		else if (b->set_rx_rss_quad)
			ret = b->set_rx_rss_quad(1U, enable, c7_mem, dma_dev, ddr_va, ddr_pa);
		else
			ret = -EOPNOTSUPP;
	}
	bcm685xx_backend_put(b);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_set_rx_rss_core);

int bcm6856_xrdp_set_rx_rss_quad(u8 q_idx, bool enable, void __iomem *core_mem,
				 struct device *dma_dev, void *ddr_va,
				 dma_addr_t ddr_pa)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();
	int ret = -ENODEV;

	if (b) {
		if (b->set_rx_rss_quad)
			ret = b->set_rx_rss_quad(q_idx, enable, core_mem,
						 dma_dev, ddr_va, ddr_pa);
		else if (q_idx == 1U && b->set_rx_rss_core)
			ret = b->set_rx_rss_core(enable, core_mem,
						 dma_dev, ddr_va, ddr_pa);
		else
			ret = -EOPNOTSUPP;
	}
	bcm685xx_backend_put(b);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6856_xrdp_set_rx_rss_quad);

int bcm6858_xrdp_set_fp10g_core(bool enable, void __iomem *c10_mem,
				void __iomem *c10_wakeup)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();
	int ret = -ENODEV;

	if (b)
		ret = b->set_fp10g_core ?
		      b->set_fp10g_core(enable, c10_mem, c10_wakeup) :
		      -EOPNOTSUPP;
	bcm685xx_backend_put(b);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6858_xrdp_set_fp10g_core);

void bcm6858_xrdp_set_ipc_ddr_pa(dma_addr_t pa, void *va)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();

	if (b && b->set_ipc_ddr_pa)
		b->set_ipc_ddr_pa(pa, va);
	bcm685xx_backend_put(b);
}
EXPORT_SYMBOL_GPL(bcm6858_xrdp_set_ipc_ddr_pa);

int bcm6858_xrdp_set_netflow_core(bool enable, void __iomem *c13_mem,
				  void __iomem *c13_wakeup)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();
	int ret = -ENODEV;

	if (b)
		ret = b->set_netflow_core ?
		      b->set_netflow_core(enable, c13_mem, c13_wakeup) :
		      -EOPNOTSUPP;
	bcm685xx_backend_put(b);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6858_xrdp_set_netflow_core);

void bcm6858_xrdp_sync_netflow_drops(const char (*pats)[56], const u8 *lens,
				     u32 cnt)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();

	if (b && b->sync_netflow_drops)
		b->sync_netflow_drops(pats, lens, cnt);
	bcm685xx_backend_put(b);
}
EXPORT_SYMBOL_GPL(bcm6858_xrdp_sync_netflow_drops);

void bcm6858_xrdp_push_netflow_flow(u8 proto, __be32 saddr, __be32 daddr,
				    __be16 sport, __be16 dport, u16 pkt_len,
				    u32 tcam_meta)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();

	if (b && b->push_netflow_flow)
		b->push_netflow_flow(proto, saddr, daddr, sport, dport,
				     pkt_len, tcam_meta);
	bcm685xx_backend_put(b);
}
EXPORT_SYMBOL_GPL(bcm6858_xrdp_push_netflow_flow);

int bcm6858_xrdp_set_hw_tap_core(bool enable, void __iomem *c14_mem,
				 void __iomem *c14_wakeup, u32 cfg1)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();
	int ret = -ENODEV;

	if (b)
		ret = b->set_hw_tap_core ?
		      b->set_hw_tap_core(enable, c14_mem, c14_wakeup, cfg1) :
		      -EOPNOTSUPP;
	bcm685xx_backend_put(b);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6858_xrdp_set_hw_tap_core);

void bcm6858_xrdp_push_hw_tap_burst(u8 port, u32 bytes)
{
	const struct bcm685xx_xrdp_backend_ops *b = bcm685xx_backend_get();

	if (b && b->push_hw_tap_burst)
		b->push_hw_tap_burst(port, bytes);
	bcm685xx_backend_put(b);
}
EXPORT_SYMBOL_GPL(bcm6858_xrdp_push_hw_tap_burst);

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

/* -------------------------------------------------------------------------
 * BCM68580 B0 Dual BCM43684 Wi-Fi Hardware Offload (WFO) Registry
 * ------------------------------------------------------------------------- */

int bcm6858_wfo_register_radio(const struct bcm6858_wfo_radio_ops *ops)
{
	if (!ops || ops->radio_id >= BCM6858_WFO_MAX_RADIOS || !ops->priv)
		return -EINVAL;

	mutex_lock(&bcm6858_wfo_lock);
	g_wfo_radios[ops->radio_id] = *ops;
	g_wfo_radio_valid[ops->radio_id] = true;
	mutex_unlock(&bcm6858_wfo_lock);

	pr_info("bcm685xx_xrdp_core: WFO radio%u registered (%s bar0=%pa hwa=%u idma=%u msi=%u)\n",
		ops->radio_id, ops->pci_name, &ops->bar0_phys,
		ops->hwa_rx ? 1U : 0U, ops->idma_active ? 1U : 0U,
		ops->bca_msi ? 1U : 0U);
	return 0;
}
EXPORT_SYMBOL_GPL(bcm6858_wfo_register_radio);

void bcm6858_wfo_unregister_radio(u32 radio_id, void *priv)
{
	if (radio_id >= BCM6858_WFO_MAX_RADIOS)
		return;

	mutex_lock(&bcm6858_wfo_lock);
	if (g_wfo_radio_valid[radio_id] &&
	    (!priv || g_wfo_radios[radio_id].priv == priv)) {
		g_wfo_radio_valid[radio_id] = false;
		memset(&g_wfo_radios[radio_id], 0, sizeof(g_wfo_radios[radio_id]));
	}
	mutex_unlock(&bcm6858_wfo_lock);
}
EXPORT_SYMBOL_GPL(bcm6858_wfo_unregister_radio);

int bcm6858_wfo_get_radio_info(u32 radio_id, struct bcm6858_wfo_radio_ops *out)
{
	int ret = -ENODEV;

	if (radio_id >= BCM6858_WFO_MAX_RADIOS || !out)
		return -EINVAL;

	mutex_lock(&bcm6858_wfo_lock);
	if (g_wfo_radio_valid[radio_id]) {
		*out = g_wfo_radios[radio_id];
		ret = 0;
	}
	mutex_unlock(&bcm6858_wfo_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6858_wfo_get_radio_info);

int bcm6858_wfo_config_d2h_doorbell(u32 radio_id, u16 ring_id, u64 db_addr,
				    u32 db_value, u16 db_items, u16 db_msecs)
{
	struct bcm6858_wfo_radio_ops copy;
	int ret = -ENODEV;

	if (radio_id >= BCM6858_WFO_MAX_RADIOS)
		return -EINVAL;

	mutex_lock(&bcm6858_wfo_lock);
	if (g_wfo_radio_valid[radio_id] &&
	    g_wfo_radios[radio_id].config_d2h_doorbell) {
		copy = g_wfo_radios[radio_id];
		if (!copy.owner || try_module_get(copy.owner)) {
			ret = copy.config_d2h_doorbell(copy.priv, ring_id,
						       db_addr, db_value,
						       db_items, db_msecs);
			if (copy.owner)
				module_put(copy.owner);
		}
	}
	mutex_unlock(&bcm6858_wfo_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6858_wfo_config_d2h_doorbell);

int bcm6858_wfo_ping_fw_ctl(u32 radio_id, u32 *fw_ver_out)
{
	struct bcm6858_wfo_radio_ops copy;
	int ret = -ENODEV;

	if (radio_id >= BCM6858_WFO_MAX_RADIOS || !fw_ver_out)
		return -EINVAL;

	mutex_lock(&bcm6858_wfo_lock);
	if (g_wfo_radio_valid[radio_id] && g_wfo_radios[radio_id].ping_fw_ctl) {
		copy = g_wfo_radios[radio_id];
		if (!copy.owner || try_module_get(copy.owner)) {
			ret = copy.ping_fw_ctl(copy.priv, fw_ver_out);
			if (copy.owner)
				module_put(copy.owner);
		}
	}
	mutex_unlock(&bcm6858_wfo_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6858_wfo_ping_fw_ctl);

int bcm6858_wfo_read_ring_ptrs(u32 radio_id, u16 ring_id,
			       u16 *r_ptr, u16 *w_ptr)
{
	struct bcm6858_wfo_radio_ops copy;
	int ret = -ENODEV;

	if (radio_id >= BCM6858_WFO_MAX_RADIOS || !r_ptr || !w_ptr)
		return -EINVAL;

	mutex_lock(&bcm6858_wfo_lock);
	if (g_wfo_radio_valid[radio_id] && g_wfo_radios[radio_id].read_ring_ptrs) {
		copy = g_wfo_radios[radio_id];
		if (!copy.owner || try_module_get(copy.owner)) {
			ret = copy.read_ring_ptrs(copy.priv, ring_id,
						  r_ptr, w_ptr);
			if (copy.owner)
				module_put(copy.owner);
		}
	}
	mutex_unlock(&bcm6858_wfo_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6858_wfo_read_ring_ptrs);

int bcm6858_wfo_get_flowring_info(u32 radio_id, u16 flowid,
				  struct bcm6858_wfo_flowring_desc *out)
{
	struct bcm6858_wfo_radio_ops copy;
	int ret = -ENODEV;

	if (radio_id >= BCM6858_WFO_MAX_RADIOS || !out)
		return -EINVAL;

	mutex_lock(&bcm6858_wfo_lock);
	if (g_wfo_radio_valid[radio_id] && g_wfo_radios[radio_id].get_flowring_info) {
		copy = g_wfo_radios[radio_id];
		if (!copy.owner || try_module_get(copy.owner)) {
			ret = copy.get_flowring_info(copy.priv, flowid, out);
			if (copy.owner)
				module_put(copy.owner);
		}
	}
	mutex_unlock(&bcm6858_wfo_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6858_wfo_get_flowring_info);

int bcm6858_wfo_set_datapath(u32 radio_id, bool enable,
			     u64 tx_cpl_db_addr, u32 tx_cpl_db_val,
			     u64 rx_cpl_db_addr, u32 rx_cpl_db_val)
{
	struct bcm6858_wfo_radio_ops copy;
	int ret = -ENODEV;

	if (radio_id >= BCM6858_WFO_MAX_RADIOS)
		return -EINVAL;

	mutex_lock(&bcm6858_wfo_lock);
	if (g_wfo_radio_valid[radio_id] && g_wfo_radios[radio_id].set_wfo_datapath) {
		copy = g_wfo_radios[radio_id];
		if (!copy.owner || try_module_get(copy.owner)) {
			ret = copy.set_wfo_datapath(copy.priv, enable,
						    tx_cpl_db_addr, tx_cpl_db_val,
						    rx_cpl_db_addr, rx_cpl_db_val);
			if (copy.owner)
				module_put(copy.owner);
		}
	}
	mutex_unlock(&bcm6858_wfo_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6858_wfo_set_datapath);

int bcm6858_wfo_rx_deliver_fpm(u32 radio_id, u8 ifid,
			       const void *data, u32 len)
{
	struct bcm6858_wfo_radio_ops copy;
	int ret = -ENODEV;

	if (radio_id >= BCM6858_WFO_MAX_RADIOS || !data || !len)
		return -EINVAL;

	mutex_lock(&bcm6858_wfo_lock);
	if (g_wfo_radio_valid[radio_id] && g_wfo_radios[radio_id].rx_deliver_fpm) {
		copy = g_wfo_radios[radio_id];
		if (!copy.owner || try_module_get(copy.owner)) {
			ret = copy.rx_deliver_fpm(copy.priv, ifid, data, len);
			if (copy.owner)
				module_put(copy.owner);
		}
	}
	mutex_unlock(&bcm6858_wfo_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6858_wfo_rx_deliver_fpm);

int bcm6858_wfo_netdev_radio_id(struct net_device *ndev, u32 *radio_id_out)
{
	u32 r;

	if (!ndev || !radio_id_out)
		return -EINVAL;

	mutex_lock(&bcm6858_wfo_lock);
	for (r = 0; r < BCM6858_WFO_MAX_RADIOS; r++) {
		struct bcm6858_wfo_radio_ops copy;
		bool match = false;

		if (!g_wfo_radio_valid[r] || !g_wfo_radios[r].owns_netdev)
			continue;
		copy = g_wfo_radios[r];
		if (!copy.owner || try_module_get(copy.owner)) {
			match = copy.owns_netdev(copy.priv, ndev);
			if (copy.owner)
				module_put(copy.owner);
		}
		if (match) {
			*radio_id_out = r;
			mutex_unlock(&bcm6858_wfo_lock);
			return 0;
		}
	}
	mutex_unlock(&bcm6858_wfo_lock);
	return -ENODEV;
}
EXPORT_SYMBOL_GPL(bcm6858_wfo_netdev_radio_id);

int bcm6858_wfo_register_engine(const struct bcm6858_wfo_engine_ops *ops)
{
	const struct bcm6858_wfo_engine_ops *cur;
	int ret = 0;

	if (!ops)
		return -EINVAL;

	mutex_lock(&bcm6858_wfo_lock);
	cur = rcu_dereference_protected(g_wfo_engine,
					lockdep_is_held(&bcm6858_wfo_lock));
	if (cur && cur != ops)
		ret = -EBUSY;
	else
		rcu_assign_pointer(g_wfo_engine, ops);
	mutex_unlock(&bcm6858_wfo_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6858_wfo_register_engine);

void bcm6858_wfo_unregister_engine(const struct bcm6858_wfo_engine_ops *ops)
{
	const struct bcm6858_wfo_engine_ops *cur;
	bool removed = false;

	mutex_lock(&bcm6858_wfo_lock);
	cur = rcu_dereference_protected(g_wfo_engine,
					lockdep_is_held(&bcm6858_wfo_lock));
	if (cur == ops) {
		RCU_INIT_POINTER(g_wfo_engine, NULL);
		removed = true;
	}
	mutex_unlock(&bcm6858_wfo_lock);
	if (removed)
		synchronize_rcu();
}
EXPORT_SYMBOL_GPL(bcm6858_wfo_unregister_engine);

void bcm6858_wfo_notify_flowring_create(u32 radio_id,
					const struct bcm6858_wfo_flowring_desc *desc)
{
	const struct bcm6858_wfo_engine_ops *e;

	rcu_read_lock();
	e = rcu_dereference(g_wfo_engine);
	if (e && e->on_flowring_create)
		e->on_flowring_create(radio_id, desc);
	rcu_read_unlock();
}
EXPORT_SYMBOL_GPL(bcm6858_wfo_notify_flowring_create);

void bcm6858_wfo_notify_flowring_delete(u32 radio_id, u16 flowid)
{
	const struct bcm6858_wfo_engine_ops *e;

	rcu_read_lock();
	e = rcu_dereference(g_wfo_engine);
	if (e && e->on_flowring_delete)
		e->on_flowring_delete(radio_id, flowid);
	rcu_read_unlock();
}
EXPORT_SYMBOL_GPL(bcm6858_wfo_notify_flowring_delete);

bool bcm6858_wfo_is_flowring_offloaded(u32 radio_id, u16 flowid)
{
	const struct bcm6858_wfo_engine_ops *e;
	bool ret = false;

	rcu_read_lock();
	e = rcu_dereference(g_wfo_engine);
	if (e && e->is_flowring_offloaded)
		ret = e->is_flowring_offloaded(radio_id, flowid);
	rcu_read_unlock();
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6858_wfo_is_flowring_offloaded);

int bcm6858_wfo_tx_inject_skb(u32 radio_id, u16 flowid, struct sk_buff *skb)
{
	const struct bcm6858_wfo_engine_ops *e;
	int ret = -EOPNOTSUPP;

	rcu_read_lock();
	e = rcu_dereference(g_wfo_engine);
	if (e && e->tx_inject_skb)
		ret = e->tx_inject_skb(radio_id, flowid, skb);
	rcu_read_unlock();
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6858_wfo_tx_inject_skb);

bool bcm6858_wfo_handle_fpm_txcpl(u32 radio_id, u32 pktid, u16 flowid)
{
	const struct bcm6858_wfo_engine_ops *e;
	bool handled = false;

	rcu_read_lock();
	e = rcu_dereference(g_wfo_engine);
	if (e && e->handle_fpm_txcpl)
		handled = e->handle_fpm_txcpl(radio_id, pktid, flowid);
	rcu_read_unlock();
	return handled;
}
EXPORT_SYMBOL_GPL(bcm6858_wfo_handle_fpm_txcpl);

bool bcm6858_wfo_handle_fpm_rxcpl(u32 radio_id, u32 pktid, u16 data_len,
				  u8 data_off, u8 ifid, u8 flags)
{
	const struct bcm6858_wfo_engine_ops *e;
	bool handled = false;

	rcu_read_lock();
	e = rcu_dereference(g_wfo_engine);
	if (e && e->handle_fpm_rxcpl)
		handled = e->handle_fpm_rxcpl(radio_id, pktid, data_len,
					      data_off, ifid, flags);
	rcu_read_unlock();
	return handled;
}
EXPORT_SYMBOL_GPL(bcm6858_wfo_handle_fpm_rxcpl);

int bcm6858_wfo_setup_tc(u32 radio_id, struct net_device *ndev,
			 enum tc_setup_type type, void *type_data)
{
	const struct bcm6858_wfo_engine_ops *e;
	struct module *owner = NULL;
	int (*fn)(u32, struct net_device *, enum tc_setup_type, void *) = NULL;
	int ret = -EOPNOTSUPP;

	if (radio_id >= BCM6858_WFO_MAX_RADIOS || !ndev)
		return -EINVAL;

	rcu_read_lock();
	e = rcu_dereference(g_wfo_engine);
	if (e && e->setup_tc) {
		owner = e->owner;
		if (!owner || try_module_get(owner))
			fn = e->setup_tc;
	}
	rcu_read_unlock();

	if (fn) {
		ret = fn(radio_id, ndev, type, type_data);
		if (owner)
			module_put(owner);
	}
	return ret;
}
EXPORT_SYMBOL_GPL(bcm6858_wfo_setup_tc);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Broadcom BCM685xx OpenWrt Contributors");
MODULE_DESCRIPTION("Broadcom BCM685xx Shared XRDP Offload & PMC Dispatch Core");
