/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Shared offload registration interface between built-in bcm6856_xrdp
 * and loadable bcm6856_natc flow-offload module (avoids circular deps).
 */

#ifndef _LINUX_BCM6856_XRDP_OFFLOAD_H_
#define _LINUX_BCM6856_XRDP_OFFLOAD_H_

#include <linux/netdevice.h>
#include <linux/types.h>

struct module;

struct bcm6856_rnr_offload_ops {
	struct module *owner;
	int (*setup_tc)(struct net_device *ndev, u8 port_id,
			enum tc_setup_type type, void *type_data);
	/* Returns CNPL color: 2=Green, 1=Yellow, 0=Red (drop) */
	u8 (*police_tx)(u8 port_id, u16 pkt_len);
};

int bcm6856_xrdp_register_offload(const struct bcm6856_rnr_offload_ops *ops);
void bcm6856_xrdp_unregister_offload(const struct bcm6856_rnr_offload_ops *ops);
void bcm6856_xrdp_set_policer_mask(u32 mask);
int bcm6856_xrdp_netdev_port_id(struct net_device *ndev, u8 *port_id);
int bcm6856_xrdp_alloc_smac_idx(const u8 *mac, u8 *idx_out);
int bcm6856_xrdp_alloc_encap_idx(u16 vlan_id, u16 pppoe_sid, u8 *idx_out);
int bcm6856_xrdp_set_fastpath(bool enable);
phys_addr_t bcm6856_xrdp_get_fpm_phys(void);

/* Spinlock-serialized BPCM (0xffb20100) and Pinmux (0xff800554) helpers */
int bcm6856_xrdp_bpcm_read(u32 dev, u32 word, u32 *out);
int bcm6856_xrdp_bpcm_write(u32 dev, u32 word, u32 value);
bool bcm6856_xrdp_rnr_is_powered(int core);
int bcm6856_xrdp_set_pinmux(u32 pin, u32 func);

/* Multi-core Runner packet-plane datapath hooks (v3.0 real packet-plane engines) */
void bcm6856_xrdp_set_dispatch_mask(u32 mask);
int bcm6856_xrdp_set_tx_core(bool enable, void __iomem *c1_mem,
			     void __iomem *c1_wakeup);
void bcm6856_xrdp_reclaim_tx_core(void __iomem *c1_mem);
int bcm6856_xrdp_set_rx_dma_core(bool enable, void __iomem *c3_mem,
				 struct device *dma_dev, void *ddr_va,
				 dma_addr_t ddr_pa);
int bcm6856_xrdp_set_rx_rss_core(bool enable, void __iomem *c7_mem,
				 struct device *dma_dev, void *ddr_va,
				 dma_addr_t ddr_pa);
void bcm6856_xrdp_set_dpi_core(bool enable, void __iomem *c2_mem,
			       void __iomem *c2_wakeup,
			       void *ddr_va, dma_addr_t ddr_pa);
int bcm6856_xrdp_alloc_pktgen_buf(u32 port_id, u32 len, u32 *fpm_idx_out,
				  void **va_out);
void bcm6856_xrdp_free_pktgen_buf(u32 fpm_idx, u32 len);
u32 bcm6856_xrdp_read_umac_tx_pkts(u32 port_id);
void bcm6856_xrdp_sync_host_tx_cnt(u8 out_cnt[6]);
void bcm6856_xrdp_pktgen_tx_quiesce(bool quiesce);
void bcm6856_xrdp_resync_host_tx_cnt(u8 out_cnt[6]);

/* Core 0 hardware TCAM (0x82e00000) classifier control & per-rule hit readback */
void bcm6856_xrdp_set_tcam_enabled(bool enable);
void bcm6856_xrdp_get_tcam_stats(u32 *hits, u32 *drops, u32 *bypass,
				 u32 *direct, u32 *qos);
u32 bcm6856_xrdp_get_tcam_rule_hits(u16 slot);
void bcm6856_xrdp_clear_tcam_rule_hits(u16 slot, bool all);

#endif /* _LINUX_BCM6856_XRDP_OFFLOAD_H_ */
