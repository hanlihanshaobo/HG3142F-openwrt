/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef RTL9617C_FE_PRIV_H
#define RTL9617C_FE_PRIV_H

#include <linux/bitmap.h>
#include <linux/etherdevice.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/rcupdate.h>
#include <linux/regmap.h>
#include <linux/rhashtable.h>
#include <linux/workqueue.h>
#include <net/flow_offload.h>

#include "rtl9617c_regs.h"
#include "fe.h"
#include "fe_hw.h"

/*
 * Physical EIF rows: RTL9617C L3FE_GLB_EGRESS_L3_IF_TBL_ACCESS.addr[4:0].
 * ca-ne.ko fe_l3e_if_tbl_table @0x27cec0 declares 0x20 rows.
 * GPL rtk_8277c_asicDriver.c hashIntfIdx2HwIntfIdx_mapping maps hash
 * indices 32..63 to physical rows 16..31 with dual-header semantics;
 * they are not additional physical EIF rows.
 */
#define FE_INTERFACES			32
#define FE_COUNTERS			32
#define FE_ACCT_MAX_DEVS		5
#define FE_TUNNEL_EIF_RESERVE		8
#define FE_SOURCE_MACS			15
#define FE_LAN_PORTS			5
#define FE_MTUS				16
#define FE_CAM_PROTOCOLS		3
#define FE_LPB_ENTRIES			2
#define FE_DEEPQ_DEST			32
#define FE_SOURCE_P6			6
#define FE_SOURCE_PON			7
#define FE_SOURCE_WIFI			18
#define FE_WIFI_MASKS			4

struct rtl_fe_bridge;
struct rtl_fe_cls_state;
struct rtl_fe_mcast;
struct rtl_fe_mcast_l3;
struct rtl_fe_napt6;
struct rtl_fe_tunnel;
struct rtl_itu_paths;
struct rtl_te_flow;

struct rtl_fe_cam_protocol {
	u32 saved[RTL_FE_CAM_WORDS];
	u8 bank;
	u8 index;
	bool created;
};

struct rtl_fe_port {
	struct list_head list;
	struct rtl_fe *fe;
	struct net_device *netdev;
	unsigned int source;
	unsigned int destination;
	unsigned int llid;
	unsigned int wifi_id;
	unsigned int bindings;
	bool retired;
};

struct rtl_fe_wifi_peer {
	struct list_head list;
	struct rtl_fe_port *port;
	u8 address[ETH_ALEN];
	unsigned int destination;
};

struct rtl_fe_mac {
	unsigned int users;
	u32 saved[RTL_FE_SMAC_WORDS];
	u8 address[ETH_ALEN];
};

struct rtl_fe_dest_mac {
	struct list_head list;
	unsigned int users;
	unsigned int index;
	u32 saved[RTL_FE_FDB_WORDS];
	u8 address[ETH_ALEN];
	bool created;
	bool ready;
};

struct rtl_fe_acct_dev {
	int ifindex;
	u8 trim;
};

struct rtl_fe_acct_chain {
	u8 count;
	struct rtl_fe_acct_dev devs[FE_ACCT_MAX_DEVS];
};

struct rtl_fe_rx_acct {
	struct rtl_fe_acct_chain chain;
	unsigned int users;
	u64 rx_bytes_prev;
	u32 rx_packets_prev;
	u64 total_bytes;
	u64 total_packets;
};

struct rtl_fe_interface {
	unsigned int users;
	u32 saved;
	unsigned int source_mac;
	unsigned int pppoe;
	bool counted;
	struct rtl_fe_acct_chain acct;
	u64 tx_bytes_prev;
	u32 tx_packets_prev;
	u64 total_bytes;
	u64 total_packets;
};

struct rtl_fe_mtu {
	unsigned int users;
	unsigned int size;
	unsigned int saved;
};

struct rtl_fe_bridge_tag {
	u16 tci;
	u16 protocol;
};

struct rtl_fe_flow {
	struct rhash_head node;
	struct list_head list;
	struct list_head retry;
	struct list_head bridge_list;
	struct list_head mcast_l3_list;
	struct rcu_head rcu;
	unsigned long cookie;
	u64 gen;
	unsigned long lastused;
	struct rtl_fe_port *input;
	struct rtl_fe_port *output;
	struct rtl_fe_dest_mac *dest_mac;
	enum rtl_fe_rule_kind kind;
	unsigned int hash_index;
	unsigned int counter;
	unsigned int source_mac;
	unsigned int destination_index;
	unsigned int pppoe;
	unsigned int mtu_index;
	unsigned int ingress_session;
	u16 crc16;
	u16 ethernet_protocol;
	u8 ethernet_bytes;
	u8 cos;
	u8 protocol;
	u8 ethernet_source[ETH_ALEN];
	u8 hostpol_source[ETH_ALEN];
	u8 destination[ETH_ALEN];
	u64 bytes;
	u32 packets;
	bool learned;
	bool cos_set;
	bool deep_queue;
	unsigned int bridge_index;
	unsigned int bridge_ingress;
	unsigned int bridge_egress;
	u16 bridge_vid;
	u16 bridge_ppp_protocol;
	u8 bridge_tags;
	struct rtl_fe_bridge_tag bridge_tag[2];
	bool mcast;
	bool mcast_l3;
	u16 mcast_mcgid;
	u16 mcast_hw_index;
	void *mcast_l3_meta;
	bool source_owned;
	bool interface_owned;
	bool mtu_owned;
	/* L3TE policer slot handed out by rtl_te_policer_alloc(); pol_owned is
	 * the single source of truth for the slot lifecycle.
	 */
	u8 pol_slot;
	bool pol_owned;
	/* Host Policing binding: pol_slot belongs to a MAC table entry, so this
	 * flow only points POL_ID at it and must never free it (pol_owned stays
	 * false).  pol_bound means the action carries a POL_ID at all (owned or
	 * borrowed) and drives the debugfs dump; pol_host marks the borrowed case.
	 */
	bool pol_host;
	bool pol_bound;
	/* L3TE POL2 hardware audit group slot (1..31 UL, 33..63 DL); orthogonal
	 * to POL1 host/flow policing so both can run concurrently on one flow.
	 */
	u8 pol2_slot;
	bool pol2_bound;
	/* L3TE POL3 per-port ingress policer slot (1..7 for Ethernet ports
	 * 0..6); orthogonal to POL1 and POL2 so all three coexist on one flow.
	 */
	u8 pol3_slot;
	bool pol3_bound;
	bool tunnel_owned;
	u8 dual_index;
	u16 l2tp_alt_sport;
	bool mirror_flow;
	u8 rx_acct_idx;
	bool rx_acct_owned;
	bool hw_counted;
	bool counted;
	bool age_swept;
	bool hashed;
	bool published;
	bool installed;
	bool deleting;
};

struct rtl_fe_rule {
	enum rtl_fe_rule_kind kind;
	struct rtl_fe_key key;
	struct rtl_fe_action action;
	struct rtl_fe_port *input;
	struct rtl_fe_port *output;
	struct rtl_fe_vlan vlan[2];
	u8 vlan_count;
	bool vlan_exact;
	bool cos_set;
	u8 protocol;
	u16 ingress_tci[2];
	u8 ppp_protocol_slot;
	u16 ethernet_protocol;
	bool pppoe_input;
	unsigned int pppoe_session;
	unsigned int egress_pppoe;
	unsigned int mtu;
	/* FLOW_ACTION_POLICE, already reduced by rtl_fe_police_encode() to the
	 * one shape the L3TE profile can express (kbps rate, 12 bit burst).
	 */
	u32 police_kbps;
	u32 police_burst;
	bool police;
	/* DS-Lite / 6RD / L2TP / PPTP tunnel request parsed from
	 * FLOW_DISSECTOR_KEY_ENC_* and FLOW_ACTION_TUNNEL_ENCAP/DECAP.
	 * tunnel_type is an enum rtl_fe_dual_type; zero means an ordinary
	 * flow.  Addresses are in network byte order (16 bytes for IPv6,
	 * first 4 bytes for IPv4).
	 */
	u8 tunnel_type;
	bool tunnel_decap;
	u8 tunnel_af;
	u8 tunnel_ppp_len;
	u8 tunnel_flags;
	u16 tunnel_sport;
	u16 tunnel_dport;
	u16 tunnel_tid;
	u16 tunnel_sid;
	u16 tunnel_peer_tid;
	u16 tunnel_peer_sid;
	u32 tunnel_vni;
	u32 tunnel_gre_seq;
	u32 tunnel_gre_ack;
	u8 tunnel_src[16];
	u8 tunnel_dst[16];
	u8 ethernet_bytes;
	u8 source[ETH_ALEN];
	u8 destination[ETH_ALEN];
	u8 hostpol_source[ETH_ALEN];
	bool hostpol_resolved;
	bool hostpol_found;
	struct rtl_fe_acct_chain in_acct;
	struct rtl_fe_acct_chain out_acct;
};

struct rtl_fe {
	struct device *dev;
	struct regmap *regs;
	/* L3TE flow policer register layer (&struct rtl9617c_ni::te).  NULL when
	 * the NI side did not hand one over; FLOW_ACTION_POLICE is then refused
	 * with -EOPNOTSUPP instead of being silently ignored.
	 */
	struct rtl_te_flow *te;
	void __iomem *axi;
	struct mutex lock;
	struct delayed_work cleanup_work;
	struct delayed_work acct_work;
	struct delayed_work age_work;
	struct rtl_fe_flow **slot_flows;
	u32 *age_row_mask;
	unsigned int retired_ports;
	struct list_head ports;
	struct list_head flows;
	struct list_head wifi_peers;
	struct list_head retries;
	struct list_head bridge_flows;
	struct list_head mcast_l3_flows;
	struct list_head dest_macs;
	struct list_head blocks;
	struct rhashtable cookies;
	atomic64_t flow_gen;
	void *memory;
	dma_addr_t dma;
	struct notifier_block netdev_nb;
	struct notifier_block neigh_nb;
	struct work_struct neigh_work;
	spinlock_t neigh_lock;
	u8 neigh_macs[16][ETH_ALEN];
	unsigned int neigh_count;
	bool neigh_flush_all;
	unsigned int bindings;
	bool pon_attached;
	bool enabled;
	bool prepared;
	bool napt6_active;
	bool dual_hdr_active;
	bool lan_deepq;
	bool mirror_enabled;
	bool mirror_selective;
	u8 mirror_arg0;
	u8 mirror_arg1;
	u8 mirror_arg2;
	u16 mirror_len;
	int error;
	u64 installs;
	u64 deletes;
	u64 misses;
	u32 *saved;
	u32 mask_saved[RTL_FE_MASK_WORDS];
	u32 wifi_mask_saved[FE_WIFI_MASKS][RTL_FE_MASK_WORDS];
	u32 bridge_mask_saved[3][RTL_FE_MASK_WORDS];
	u32 wifi_ippb_saved;
	struct rtl_fe_cam_protocol protocol_cam[FE_CAM_PROTOCOLS];
	u8 ppp_protocol_ids[2];
	u32 lan_saved[FE_LAN_PORTS];
	u32 xge_saved;
	u32 classifier_saved[FE_LPB_ENTRIES][RTL_FE_CLASSIFIER_WORDS];
	u32 lpb3_saved[RTL_FE_LPB_WORDS];
	u32 dual_dos_saved;
	u32 l2tp_sport_saved;
	u16 l2tp_alt_sport;
	unsigned int l2tp_alt_refs;
	struct rtl_fe_mac source_macs[FE_SOURCE_MACS];
	struct rtl_fe_interface interfaces[FE_INTERFACES];
	struct rtl_fe_rx_acct rx_acct[FE_INTERFACES];
	struct rtl_fe_mtu mtus[FE_MTUS];
	struct rtl_itu_paths *itu_paths;
	struct net_device *itu_netdev;
	struct rtl_fe_bridge *bridge;
	struct rtl_fe_cls_state *cls;
	struct rtl_fe_mcast *mcast;
	struct rtl_fe_mcast_l3 *mcast_l3;
	struct rtl_fe_napt6 *napt6;
	struct rtl_fe_tunnel *tunnel;
	struct dentry *debugfs;
	DECLARE_BITMAP(hashes, RTL_FE_HASH_ENTRIES);
	DECLARE_BITMAP(counters, FE_INTERFACES);
};

static inline u32 rtl_fe_read(struct rtl_fe *fe, unsigned int reg)
{
	return rtl_ne_read(fe->regs, reg);
}

static inline void rtl_fe_write(struct rtl_fe *fe, unsigned int reg, u32 val)
{
	rtl_ne_write(fe->regs, reg, val);
}

static inline void rtl_fe_rmw(struct rtl_fe *fe, unsigned int reg, u32 clear,
			      u32 set)
{
	rtl_ne_rmw(fe->regs, reg, clear, set);
}

static inline bool rtl_fe_is_enabled(struct rtl_fe *fe)
{
	return READ_ONCE(fe->enabled);
}

static inline bool rtl_fe_has_bindings(struct rtl_fe *fe)
{
	return READ_ONCE(fe->bindings);
}

static inline bool rtl_fe_is_lan_dest(unsigned int dest)
{
	return dest < FE_LAN_PORTS || dest == FE_SOURCE_P6;
}

static inline bool rtl_fe_use_deep_queue(const struct rtl_fe *fe,
					 const struct rtl_fe_port *in,
					 const struct rtl_fe_port *out)
{
	if (out->destination >= FE_DEEPQ_DEST)
		return true;
	return fe->lan_deepq &&
	       (in->source == FE_SOURCE_PON ||
		in->source == FE_SOURCE_WIFI ||
		rtl_fe_is_lan_dest(in->source)) &&
	       rtl_fe_is_lan_dest(out->destination);
}

struct rtl_fe_port *rtl_fe_port_find(struct rtl_fe *fe, struct net_device *netdev);
int rtl_fe_vlan_tpid(__be16 protocol);
int rtl_fe_install(struct rtl_fe_port *port, struct rtl_fe_rule *rule,
		   unsigned long cookie, struct rtl_fe_flow **out);
int rtl_fe_delete(struct rtl_fe *fe, struct rtl_fe_flow *flow);
void rtl_fe_invalidate_wifi_mac(struct rtl_fe *fe, const u8 *addr);
int rtl_fe_napt6_reload(struct rtl_fe *fe);

struct rtl9617c_bridge_tag;

int rtl_fe_itu_rule(struct rtl_fe_rule *rule);
int rtl_fe_itu_learn(struct rtl_fe_rule *rule, unsigned int gem, u64 generation);
int rtl_fe_itu_mcast_downstream(struct rtl_fe_rule *rule, unsigned int gem,
				u64 generation, u8 wire_tags,
				const struct rtl9617c_bridge_tag *wire_tag);

struct rtl_fe_bridge *rtl_fe_bridge_start(struct rtl_fe *fe);
void rtl_fe_bridge_stop(struct rtl_fe_bridge *bridge);
void rtl_fe_bridge_flow_removed(struct rtl_fe *fe);

#endif
