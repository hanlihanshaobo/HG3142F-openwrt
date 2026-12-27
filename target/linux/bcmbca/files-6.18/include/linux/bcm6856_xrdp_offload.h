/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Shared offload & PON WAN datapath registration interface between built-in
 * bcm6856_xrdp and loadable bcm6856_natc / bcm6856_pon modules (no circular deps).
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
void bcm6856_xrdp_free_smac_idx(u8 idx);
int bcm6856_xrdp_alloc_encap_idx(u16 vlan_id, u16 pppoe_sid, u8 *idx_out);
void bcm6856_xrdp_free_encap_idx(u8 idx);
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
void bcm6856_xrdp_sync_host_tx_cnt(u8 out_cnt[7]);
void bcm6856_xrdp_pktgen_tx_quiesce(bool quiesce);
void bcm6856_xrdp_resync_host_tx_cnt(u8 out_cnt[7]);

/* Core 0 hardware TCAM (0x82e00000) classifier control & per-rule hit readback */
void bcm6856_xrdp_set_tcam_enabled(bool enable);
void bcm6856_xrdp_get_tcam_stats(u32 *hits, u32 *drops, u32 *bypass,
				 u32 *direct, u32 *qos);
u32 bcm6856_xrdp_get_tcam_rule_hits(u16 slot);
void bcm6856_xrdp_clear_tcam_rule_hits(u16 slot, bool all);

/* -------------------------------------------------------------------------
 * XRDP PON WAN (BBH_RX_WAN / BBH_TX_WAN / DMA1 / SDMA1 / pon0 port 6) API
 * ------------------------------------------------------------------------- */
enum bcm6856_xrdp_pon_mode {
	BCM6856_XRDP_PON_NONE = 0,
	BCM6856_XRDP_PON_GPON = 1,
	BCM6856_XRDP_PON_XGPON = 2,
	BCM6856_XRDP_PON_EPON1G = 3,
	BCM6856_XRDP_PON_EPON10G = 4,
};

struct bcm6856_xrdp_pon_ops {
	struct module *owner;
	/* Invoked in XRDP NAPI softirq context (must NOT sleep!) */
	void (*rx_omci)(const u8 *data, u32 len, u16 gem_flow, void *ctx);
	void (*rx_ploam)(const u8 *data, u32 len, void *ctx);
	void (*rx_oam)(const u8 *data, u32 len, u8 llid_idx, u16 ethertype,
		       void *ctx);
	void *ctx;
};

int bcm6856_xrdp_register_pon_ops(const struct bcm6856_xrdp_pon_ops *ops);
void bcm6856_xrdp_unregister_pon_ops(void);
int bcm6856_xrdp_pon_configure(enum bcm6856_xrdp_pon_mode mode, bool enable);
int bcm6856_xrdp_pon_set_link(bool up, u32 speed_mbps);
int bcm6856_xrdp_pon_cfg_flow(u8 wan_flow, u16 gem_port_id, u8 tcont_q,
			      bool is_omci, bool enc_en, bool enable);
int bcm6856_xrdp_pon_set_default_tx(u8 wan_flow, u8 tcont_q);
int bcm6856_xrdp_pon_flush_tcont(u8 tcont_q);
int bcm6856_xrdp_pon_xmit_raw(const u8 *data, u32 len, u8 wan_flow, u8 tcont_q);
int bcm6856_xrdp_pon_get_stats(u32 *bbh_rx_in, u32 *bbh_rx_err,
			       u32 *bbh_tx_pkt, u32 *bbh_tx_drop);
int bcm6856_xrdp_pon_get_bbh_diag(u32 *tx_ddr_pd, u32 *tx_sram_pd,
				  u32 *tx_flush, u32 *rx_cong,
				  u32 *rx_nosbpm);
void bcm6856_xrdp_pon_add_offload_rx(u64 pkts, u64 bytes);

#endif /* _LINUX_BCM6856_XRDP_OFFLOAD_H_ */
