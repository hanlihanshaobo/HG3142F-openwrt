/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Pure Linux kernel ABI between Wi-Fi host drivers (e.g. rtw89) and the
 * standalone Realtek RTL9617C Packet Engine WFO module (rtl9617c-wfo.ko).
 *
 * Neither side leaks backports/mac80211 internal headers or PE ring
 * internals across this boundary.
 */
#ifndef _LINUX_RTL9617C_WFO_H
#define _LINUX_RTL9617C_WFO_H

#include <linux/if_ether.h>
#include <linux/types.h>

struct dentry;
struct device;
struct list_head;
struct module;
struct net_device;
struct seq_file;
struct sk_buff;

#define RTL9617C_WFO_ABI_VERSION	0x00010001U
#define RTL9617C_WFO_MAX_MACIDS		128U
#define RTL9617C_WFO_MAX_TIDS		8U
#define RTL9617C_WFO_MAX_VIFS		16U

enum rtl9617c_wfo_chip {
	RTL9617C_WFO_CHIP_8852C = 0,
	RTL9617C_WFO_CHIP_8192XB = 1,
};

enum rtl9617c_wfo_iftype {
	RTL9617C_WFO_IFTYPE_UNSPEC = 0,
	RTL9617C_WFO_IFTYPE_AP = 1,
	RTL9617C_WFO_IFTYPE_STA = 2,
};

enum rtl9617c_wfo_bw {
	RTL9617C_WFO_BW_20 = 0,
	RTL9617C_WFO_BW_40 = 1,
	RTL9617C_WFO_BW_80 = 2,
	RTL9617C_WFO_BW_160 = 3,
};

enum rtl9617c_wfo_ba_action {
	RTL9617C_WFO_BA_TX_START = 0,
	RTL9617C_WFO_BA_TX_OPERATIONAL = 1,
	RTL9617C_WFO_BA_TX_STOP = 2,
	RTL9617C_WFO_BA_RX_START = 3,
	RTL9617C_WFO_BA_RX_STOP = 4,
};

struct rtl9617c_wfo_hw_caps {
	bool rx_inline;
	bool tx_status_no_ampdu_len;
	bool tx_frag_list;
	bool netdev_sg;
	bool netdev_ip_csum;
	u16 max_tx_fragments;
	u16 max_rx_agg_subframes;
	u8 tx_sk_pacing_shift;
};

struct rtl9617c_wfo_vif_info {
	enum rtl9617c_wfo_iftype iftype;
	u8 mac_id;
	u8 addr[ETH_ALEN];
	struct net_device *netdev;
};

struct rtl9617c_wfo_sta_caps {
	u8 macid;
	enum rtl9617c_wfo_iftype iftype;
	u8 addr[ETH_ALEN];
	u8 bssid[ETH_ALEN];
	struct net_device *netdev;
	bool wme;
	bool has_ht;
	bool has_vht;
	bool has_he;
	bool smps_static;
	bool smps_dynamic;
	bool ldpc;
	bool sgi;
	bool bfee_capable;
	bool bfee_he;
	bool bfee_cb;
	u8 bfee_dimensions;
	u8 rx_nss;
	u8 bw;
	u8 ampdu_density;
	u8 max_amsdu_subframes;
	u8 uapsd_queues;
	u16 max_amsdu_len;
	u16 ht_mcs_mask;
};

struct rtl9617c_wfo_tx_info {
	u8 macid;
	u8 ch_dma;
	u8 tid;
	u8 ampdu_num;
	u8 ampdu_density;
	u8 gi_ltf;
	u8 data_bw;
	u8 sec_cam_idx;
	u8 sec_keyid;
	u8 sec_seq[6];
	u16 data_rate;
	bool use_rate;
	bool agg_en;
	bool encap;
	bool no_ack;
	bool no_ps_buffer;
	bool ps_response;
	bool is_ap_vif;
	bool sec_en;
	bool sec_pairwise_ccmp;
	bool has_hw_key;
};

struct rtl9617c_wfo_rx_meta {
	bool is_wifi;
	bool is_data_present;
	u8 macid;
	u8 tid;
	u16 fc;
	u16 seq_ctrl;
	u32 pkt_size;
	u8 ta[ETH_ALEN];
	u8 bssid[ETH_ALEN];
};

typedef bool (*rtl9617c_wfo_txq_hold_fn)(void *wfo_ctx, u8 macid, u8 ac,
					 u8 tid);

struct rtl9617c_wfo_host_ops {
	/* Register access (PCI BAR2 mapped by Wi-Fi host driver) */
	u16 (*read16)(void *host_ctx, u32 addr);
	u32 (*read32)(void *host_ctx, u32 addr);
	void (*write16)(void *host_ctx, u32 addr, u16 val);
	void (*write32)(void *host_ctx, u32 addr, u32 val);
	void (*write8_clr)(void *host_ctx, u32 addr, u8 mask);
	void (*write32_set)(void *host_ctx, u32 addr, u32 mask);
	void (*write32_clr)(void *host_ctx, u32 addr, u32 mask);
	void (*write32_mask)(void *host_ctx, u32 addr, u32 mask, u32 data);

	/* Fast-path state synchronization back into host adapter */
	void (*set_state)(void *host_ctx, bool attached, bool tx_active,
			  bool rx_owned);

	/* PCI IRQ / NAPI handoff */
	void (*quiesce_irq_napi)(void *host_ctx);
	void (*restore_irq)(void *host_ctx);

	/* Host queue & TX/RX data path */
	void (*stop_queues)(void *host_ctx);
	void (*wake_queues)(void *host_ctx);
	void (*drain_txqs)(void *host_ctx, bool flush_tail, u32 tail_bytes,
			   rtl9617c_wfo_txq_hold_fn hold_fn, void *wfo_ctx,
			   bool *rearm_tail);
	void (*complete_tx)(void *host_ctx, struct sk_buff *skb, u8 tx_status,
			    bool polluted, bool firmware_rate, u8 macid,
			    const u8 *peer_addr, const u8 *bssid,
			    __le16 seq_ctrl, bool restore_seq,
			    struct list_head *free_list);
	void (*free_tx_skb)(void *host_ctx, struct sk_buff *skb);
	int (*deliver_rx)(void *host_ctx, const u8 *buf, u32 written,
			  struct rtl9617c_wfo_rx_meta *meta);

	/* Uplink BA/PN shortcut state sync */
	bool (*rx_shortcut_snapshot)(void *host_ctx, const u8 *sta_addr,
				     const u8 *bssid, u8 macid, u8 tid,
				     u16 *sn, u8 pn[6]);
	void (*rx_shortcut_sync)(void *host_ctx, const u8 *sta_addr,
				 const u8 *bssid, u8 macid, u8 tid, u16 sn,
				 const u8 pn[6], u32 frames, u32 msdus,
				 u32 bytes);

	/* STA feedback & H2C control */
	void (*sta_set_buffered)(void *host_ctx, const u8 *sta_addr,
				 const u8 *bssid, u16 tid_mask);
	void (*sta_tx_ba_activity)(void *host_ctx, const u8 *sta_addr,
				   const u8 *bssid, u8 tid, bool start);
	bool (*get_sta_caps)(void *host_ctx, const u8 *sta_addr,
			     const u8 *bssid,
			     struct rtl9617c_wfo_sta_caps *out);
	void (*set_sta_rc_amsdu)(void *host_ctx, const u8 *sta_addr,
				 const u8 *bssid, u16 limit);
	u8 (*get_channel_busy)(void *host_ctx);
	int (*send_h2c_cmac_ext)(void *host_ctx, u8 macid, u32 w1, u32 m1,
				 u32 w2, u32 m2, u32 w3, u32 m3,
				 u32 w4, u32 m4, u32 w5, u32 m5);
	int (*send_h2c_dctl_key_pn)(void *host_ctx, u8 macid, u8 keyidx,
				    u64 pn);
	void (*replay_state)(void *host_ctx);
	void (*rx_shortcut_rate)(void *host_ctx, const u8 *sta_addr,
				 const u8 *bssid, u8 macid, u32 rx_wd1);
	void (*sta_eosp)(void *host_ctx, const u8 *sta_addr,
			 const u8 *bssid, bool send_nullfunc, u8 tid);
};

struct rtl9617c_wfo_radio_info {
	u32 abi_version;
	struct device *dev;
	u32 slot;
	enum rtl9617c_wfo_chip chip;
	bool is_ap_fw;
	u8 rfe_type;
	u8 hw_queues;
	const struct rtl9617c_wfo_host_ops *host_ops;
	void *host_ctx;
};

struct rtl9617c_wfo_backend_ops {
	struct module *owner;
	u32 abi_version;

	void *(*probe_radio)(const struct rtl9617c_wfo_radio_info *info,
			     struct rtl9617c_wfo_hw_caps *hw_caps);
	void (*free_radio)(void *wfo_ctx);
	int (*attach)(void *wfo_ctx);
	void (*detach)(void *wfo_ctx, bool restore_host);

	bool (*wake_tx_queue)(void *wfo_ctx, u8 macid, u8 ac, u8 tid,
			      bool is_ap, unsigned long depth_frames);
	int (*tx_request)(void *wfo_ctx, struct sk_buff *skb,
			  const struct rtl9617c_wfo_tx_info *tx_info);
	int (*rx_poll)(void *wfo_ctx, int budget);
	void (*rate_report)(void *wfo_ctx, u8 macid, u16 hw_rate, bool is_eht,
			    const struct rtl9617c_wfo_sta_caps *caps);
	void (*ba_session)(void *wfo_ctx, u8 macid,
			   enum rtl9617c_wfo_ba_action action, u16 tid,
			   u16 buf_size);
	int (*peer_ssn)(void *wfo_ctx, u8 macid, u16 tid);
	bool (*can_aggregate_in_amsdu)(void *wfo_ctx, u8 macid, u8 subframes,
				       u8 segments, u16 total_len, u8 tid,
				       bool has_tx_flags, bool is_ap_vif,
				       bool smps_dynamic);
	void (*key)(void *wfo_ctx, u8 macid, u8 keyidx, u8 hw_key_idx,
		    u64 tx_pn, bool pairwise_ccmp, bool added);
	int (*flush_key)(void *wfo_ctx, unsigned int hw_key_idx);
	void (*flush)(void *wfo_ctx, bool drop);
	void (*sta_add)(void *wfo_ctx, const struct rtl9617c_wfo_sta_caps *caps);
	void (*sta_remove)(void *wfo_ctx, u8 macid);
	void (*sta_assoc)(void *wfo_ctx,
			  const struct rtl9617c_wfo_sta_caps *caps,
			  bool associated);
	void (*sta_notify)(void *wfo_ctx, u8 macid, bool asleep);
	void (*vif_up)(void *wfo_ctx, const struct rtl9617c_wfo_vif_info *vif);
	void (*vif_down)(void *wfo_ctx,
			 const struct rtl9617c_wfo_vif_info *vif);
	void (*conf_tx)(void *wfo_ctx, u16 ac, u32 val);
	int (*status_show)(void *wfo_ctx, struct seq_file *m);
	bool (*release_buffered_frames)(void *wfo_ctx, u8 macid, u16 tids,
					int num_frames, bool is_uapsd,
					bool more_data);
	bool (*has_buffered_frames)(void *wfo_ctx, u8 macid, u16 tids);
};

int rtl9617c_wfo_register_backend(const struct rtl9617c_wfo_backend_ops *ops);
void rtl9617c_wfo_unregister_backend(const struct rtl9617c_wfo_backend_ops *ops);

#endif /* _LINUX_RTL9617C_WFO_H */
