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
int bcm6856_xrdp_set_rx_rss_quad(u8 q_idx, bool enable, void __iomem *core_mem,
				 struct device *dma_dev, void *ddr_va,
				 dma_addr_t ddr_pa);
int bcm6858_xrdp_set_fp10g_core(bool enable, void __iomem *c10_mem,
				void __iomem *c10_wakeup);
void bcm6858_xrdp_set_ipc_ddr_pa(dma_addr_t pa, void *va);
int bcm6858_xrdp_set_netflow_core(bool enable, void __iomem *c13_mem,
				  void __iomem *c13_wakeup);
void bcm6858_xrdp_sync_netflow_drops(const char (*pats)[56], const u8 *lens,
				     u32 cnt);
void bcm6858_xrdp_push_netflow_flow(u8 proto, __be32 saddr, __be32 daddr,
				    __be16 sport, __be16 dport, u16 pkt_len,
				    u32 tcam_meta);
int bcm6858_xrdp_set_hw_tap_core(bool enable, void __iomem *c14_mem,
				 void __iomem *c14_wakeup, u32 cfg1);
void bcm6858_xrdp_push_hw_tap_burst(u8 port, u32 bytes);
void bcm6856_xrdp_set_dpi_core(bool enable, void __iomem *c2_mem,
			       void __iomem *c2_wakeup,
			       void *ddr_va, dma_addr_t ddr_pa);
int bcm6856_xrdp_set_fdb_core(bool enable, void __iomem *c4_mem,
			      void __iomem *c4_wakeup);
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

/* -------------------------------------------------------------------------
 * Shared Multi-SoC Backend Dispatch (BCM68560 B1 / BCM68580 B0)
 * ------------------------------------------------------------------------- */
struct bcm685xx_xrdp_backend_ops {
	struct module *owner;
	const char *name;

	int (*register_offload)(const struct bcm6856_rnr_offload_ops *ops);
	void (*unregister_offload)(const struct bcm6856_rnr_offload_ops *ops);
	void (*set_policer_mask)(u32 mask);
	int (*netdev_port_id)(struct net_device *ndev, u8 *port_id);
	int (*alloc_smac_idx)(const u8 *mac, u8 *idx_out);
	void (*free_smac_idx)(u8 idx);
	int (*alloc_encap_idx)(u16 vlan_id, u16 pppoe_sid, u8 *idx_out);
	void (*free_encap_idx)(u8 idx);
	int (*set_fastpath)(bool enable);
	phys_addr_t (*get_fpm_phys)(void);

	int (*bpcm_read)(u32 dev, u32 word, u32 *out);
	int (*bpcm_write)(u32 dev, u32 word, u32 value);
	bool (*rnr_is_powered)(int core);
	int (*set_pinmux)(u32 pin, u32 func);

	void (*set_dispatch_mask)(u32 mask);
	int (*set_tx_core)(bool enable, void __iomem *c1_mem,
			   void __iomem *c1_wakeup);
	void (*reclaim_tx_core)(void __iomem *c1_mem);
	int (*set_rx_dma_core)(bool enable, void __iomem *c3_mem,
			       struct device *dma_dev, void *ddr_va,
			       dma_addr_t ddr_pa);
	int (*set_rx_rss_core)(bool enable, void __iomem *c7_mem,
			       struct device *dma_dev, void *ddr_va,
			       dma_addr_t ddr_pa);
	int (*set_rx_rss_quad)(u8 q_idx, bool enable, void __iomem *core_mem,
			       struct device *dma_dev, void *ddr_va,
			       dma_addr_t ddr_pa);
	int (*set_fp10g_core)(bool enable, void __iomem *c10_mem,
			      void __iomem *c10_wakeup);
	void (*set_ipc_ddr_pa)(dma_addr_t pa, void *va);
	int (*set_netflow_core)(bool enable, void __iomem *c13_mem,
				void __iomem *c13_wakeup);
	void (*sync_netflow_drops)(const char (*pats)[56], const u8 *lens,
				   u32 cnt);
	void (*push_netflow_flow)(u8 proto, __be32 saddr, __be32 daddr,
				  __be16 sport, __be16 dport, u16 pkt_len,
				  u32 tcam_meta);
	int (*set_hw_tap_core)(bool enable, void __iomem *c14_mem,
			       void __iomem *c14_wakeup, u32 cfg1);
	void (*push_hw_tap_burst)(u8 port, u32 bytes);
	void (*set_dpi_core)(bool enable, void __iomem *c2_mem,
			     void __iomem *c2_wakeup,
			     void *ddr_va, dma_addr_t ddr_pa);
	int (*set_fdb_core)(bool enable, void __iomem *c4_mem,
			    void __iomem *c4_wakeup);
	int (*alloc_pktgen_buf)(u32 port_id, u32 len, u32 *fpm_idx_out,
				void **va_out);
	void (*free_pktgen_buf)(u32 fpm_idx, u32 len);
	u32 (*read_umac_tx_pkts)(u32 port_id);
	void (*sync_host_tx_cnt)(u8 out_cnt[7]);
	void (*pktgen_tx_quiesce)(bool quiesce);
	void (*resync_host_tx_cnt)(u8 out_cnt[7]);

	void (*set_tcam_enabled)(bool enable);
	void (*get_tcam_stats)(u32 *hits, u32 *drops, u32 *bypass,
			       u32 *direct, u32 *qos);
	u32 (*get_tcam_rule_hits)(u16 slot);
	void (*clear_tcam_rule_hits)(u16 slot, bool all);

	int (*register_pon_ops)(const struct bcm6856_xrdp_pon_ops *ops);
	void (*unregister_pon_ops)(void);
	int (*pon_configure)(enum bcm6856_xrdp_pon_mode mode, bool enable);
	int (*pon_set_link)(bool up, u32 speed_mbps);
	int (*pon_cfg_flow)(u8 wan_flow, u16 gem_port_id, u8 tcont_q,
			    bool is_omci, bool enc_en, bool enable);
	int (*pon_set_default_tx)(u8 wan_flow, u8 tcont_q);
	int (*pon_flush_tcont)(u8 tcont_q);
	int (*pon_xmit_raw)(const u8 *data, u32 len, u8 wan_flow, u8 tcont_q);
	int (*pon_get_stats)(u32 *bbh_rx_in, u32 *bbh_rx_err,
			     u32 *bbh_tx_pkt, u32 *bbh_tx_drop);
	int (*pon_get_bbh_diag)(u32 *tx_ddr_pd, u32 *tx_sram_pd,
				u32 *tx_flush, u32 *rx_cong,
				u32 *rx_nosbpm);
	void (*pon_add_offload_rx)(u64 pkts, u64 bytes);
};

int bcm685xx_xrdp_register_backend(const struct bcm685xx_xrdp_backend_ops *ops);
void bcm685xx_xrdp_unregister_backend(const struct bcm685xx_xrdp_backend_ops *ops);

/* -------------------------------------------------------------------------
 * BCM68580 B0 PMC v2 DQM & UBUS4 Shared Helpers
 * ------------------------------------------------------------------------- */
struct bcm6858_pmc_ops {
	struct module *owner;
	int (*dqm_cmd)(u32 w0, u32 w1, u32 w2, u32 w3, u32 reply[4]);
	int (*bpcm_read)(u32 dev, u32 word, u32 *out);
	int (*bpcm_write)(u32 dev, u32 word, u32 value);
	int (*power_on_dev)(u32 dev_addr, u32 flags);
	int (*get_pvt)(u32 sel, u32 island, s32 *adc_out);
	int (*ubus4_init_master)(u32 master_id);
	int (*usb_power_up)(void);
	int (*pcie_power_up)(u32 core, bool dual_lane);
	int (*set_pinmux)(u32 pin, u32 func);
};

int bcm6858_register_pmc_ops(const struct bcm6858_pmc_ops *ops);
void bcm6858_unregister_pmc_ops(const struct bcm6858_pmc_ops *ops);

int bcm6858_pmc_dqm_cmd(u32 w0, u32 w1, u32 w2, u32 w3, u32 reply[4]);
int bcm6858_pmc_power_on_dev(u32 dev_addr, u32 flags);
int bcm6858_pmc_get_pvt(u32 sel, u32 island, s32 *adc_out);
int bcm6858_ubus4_init_master(u32 master_id);
int bcm6858_pmc_usb_power_up(void);
int bcm6858_pmc_pcie_power_up(u32 core, bool dual_lane);

/* -------------------------------------------------------------------------
 * BCM68580 B0 Dual BCM43684 Wi-Fi Hardware Offload (WFO) Registration Hub
 * Decouples loadable brcmfmac.ko from bcm6856_natc.ko (zero circular deps).
 * ------------------------------------------------------------------------- */
#define BCM6858_WFO_MAX_RADIOS		2U
#define BCM6858_WFO_COMMON_RINGS	5U
#define BCM6858_WFO_MAX_FLOWRINGS	64U
#define BCM6858_WFO_PKTID_FPM_BIT	BIT(31)

struct bcm6858_wfo_ring_desc {
	dma_addr_t buf_pa;
	dma_addr_t w_idx_pa;
	dma_addr_t r_idx_pa;
	u16 id;
	u16 nitems;
	u16 item_size;
};

struct bcm6858_wfo_flowring_desc {
	u16 flowid;
	u16 ring_id;
	u8 ifidx;
	u8 prio;
	u8 da[ETH_ALEN];
	u8 sa[ETH_ALEN];
	bool is_unicast;
	bool active;
	dma_addr_t buf_pa;
	dma_addr_t w_idx_pa;
	dma_addr_t r_idx_pa;
	u16 nitems;
	u16 item_size;
	u32 idma_dbi;
};

struct bcm6858_wfo_radio_ops {
	struct module *owner;
	void *priv;
	u32 radio_id;		/* 0 = pcie0 (5GHz -> Core 8), 1 = pcie2 (2.4GHz -> Core 9) */
	u32 pci_domain;
	char pci_name[24];
	u16 vendor;
	u16 device;
	phys_addr_t bar0_phys;
	phys_addr_t bar2_phys;
	u32 h2d_mb2_off;	/* BAR0 + 0x160 (iDMA TxPost / Control) */
	u32 h2d_db1_2_off;	/* BAR0 + 0x164 (HWA RxPost / TxCpl / RxCpl) */
	u64 msi_addr;
	u32 msi_data;
	u32 bca_flags;
	u32 bca_dcap1;
	u32 bca_hcap1;
	u32 bca_wifmt;
	u8 dma_idx_sz;
	bool bca_ipc;
	bool idma_active;
	bool hwa_rx;
	bool bca_msi;
	dma_addr_t idxbuf_pa;
	struct bcm6858_wfo_ring_desc common_rings[BCM6858_WFO_COMMON_RINGS];

	int (*config_d2h_doorbell)(void *priv, u16 ring_id, u64 db_addr,
				   u32 db_value, u16 db_items, u16 db_msecs);
	int (*ping_fw_ctl)(void *priv, u32 *fw_ver_out);
	int (*read_ring_ptrs)(void *priv, u16 ring_id,
			      u16 *r_ptr, u16 *w_ptr);
	int (*get_flowring_info)(void *priv, u16 flowid,
				 struct bcm6858_wfo_flowring_desc *out);
	int (*set_wfo_datapath)(void *priv, bool enable,
				u64 tx_cpl_db_addr, u32 tx_cpl_db_val,
				u64 rx_cpl_db_addr, u32 rx_cpl_db_val);
	int (*rx_deliver_fpm)(void *priv, u8 ifid, const void *data, u32 len);
	bool (*owns_netdev)(void *priv, struct net_device *ndev);
};

struct bcm6858_wfo_engine_ops {
	struct module *owner;
	void (*on_flowring_create)(u32 radio_id,
				   const struct bcm6858_wfo_flowring_desc *desc);
	void (*on_flowring_delete)(u32 radio_id, u16 flowid);
	bool (*is_flowring_offloaded)(u32 radio_id, u16 flowid);
	int (*tx_inject_skb)(u32 radio_id, u16 flowid, struct sk_buff *skb);
	bool (*handle_fpm_txcpl)(u32 radio_id, u32 pktid, u16 flowid);
	bool (*handle_fpm_rxcpl)(u32 radio_id, u32 pktid, u16 data_len,
				 u8 data_off, u8 ifid, u8 flags);
	int (*setup_tc)(u32 radio_id, struct net_device *ndev,
			enum tc_setup_type type, void *type_data);
};

int bcm6858_wfo_register_radio(const struct bcm6858_wfo_radio_ops *ops);
void bcm6858_wfo_unregister_radio(u32 radio_id, void *priv);
int bcm6858_wfo_get_radio_info(u32 radio_id, struct bcm6858_wfo_radio_ops *out);
int bcm6858_wfo_config_d2h_doorbell(u32 radio_id, u16 ring_id, u64 db_addr,
				    u32 db_value, u16 db_items, u16 db_msecs);
int bcm6858_wfo_ping_fw_ctl(u32 radio_id, u32 *fw_ver_out);
int bcm6858_wfo_read_ring_ptrs(u32 radio_id, u16 ring_id,
			       u16 *r_ptr, u16 *w_ptr);
int bcm6858_wfo_get_flowring_info(u32 radio_id, u16 flowid,
				  struct bcm6858_wfo_flowring_desc *out);
int bcm6858_wfo_set_datapath(u32 radio_id, bool enable,
			     u64 tx_cpl_db_addr, u32 tx_cpl_db_val,
			     u64 rx_cpl_db_addr, u32 rx_cpl_db_val);
int bcm6858_wfo_rx_deliver_fpm(u32 radio_id, u8 ifid,
			       const void *data, u32 len);
int bcm6858_wfo_netdev_radio_id(struct net_device *ndev, u32 *radio_id_out);

int bcm6858_wfo_register_engine(const struct bcm6858_wfo_engine_ops *ops);
void bcm6858_wfo_unregister_engine(const struct bcm6858_wfo_engine_ops *ops);
void bcm6858_wfo_notify_flowring_create(u32 radio_id,
					const struct bcm6858_wfo_flowring_desc *desc);
void bcm6858_wfo_notify_flowring_delete(u32 radio_id, u16 flowid);
bool bcm6858_wfo_is_flowring_offloaded(u32 radio_id, u16 flowid);
int bcm6858_wfo_tx_inject_skb(u32 radio_id, u16 flowid, struct sk_buff *skb);
bool bcm6858_wfo_handle_fpm_txcpl(u32 radio_id, u32 pktid, u16 flowid);
bool bcm6858_wfo_handle_fpm_rxcpl(u32 radio_id, u32 pktid, u16 data_len,
				  u8 data_off, u8 ifid, u8 flags);
int bcm6858_wfo_setup_tc(u32 radio_id, struct net_device *ndev,
			 enum tc_setup_type type, void *type_data);

#endif /* _LINUX_BCM6856_XRDP_OFFLOAD_H_ */
