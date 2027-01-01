// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * RTL9617C L3 multicast routing (ipmr / ip6mr MFC) hardware offload.
 *
 * Bridges Linux multicast routing proxies (omcproxy, igmpproxy, smcroute)
 * onto the RTL9617C L3FE Hash -> L2FE -> L2TM(port 11) -> NI_HV_MCE ->
 * L2FE ARB MC FIB hardware replication pipeline:
 *
 *   1. A FIB notifier on RTNL_FAMILY_IPMR / RTNL_FAMILY_IP6MR tracks active
 *      VIFs and MFC (S,G) / (*,G) routes with proper mr_cache_hold() lifetime.
 *   2. NF_INET_FORWARD hooks (priority INT_MAX, after firewall filtering)
 *      capture the 5-tuple of routed IPv4/IPv6 multicast packets when
 *      mcast_hw=1 and at least one MFC route exists.
 *   3. A workqueue running under rtnl_lock() + fe->lock resolves the egress
 *      L3 VIF to its physical NI port mask:
 *        - Bridge egress with igmp_snooping=1: exact switchdev PORT_MDB NI
 *          member mask (falling back to CPU whenever host_member or any
 *          software destination, including native Wi-Fi, joins the group).
 *        - Bridge egress with igmp_snooping=0: all active forwarding NI lower
 *          ports (falling back to CPU if any active forwarding lower port is
 *          unsupported, or if the bridge host joined the group).
 *        - Standalone NI / VLAN egress: single replication-capable port.
 *   4. An L3FE Hash entry (RTL_FE_RULE_IPV4 / RTL_FE_RULE_IPV6, MC=1,
 *      DEEPQ=0, MAC_DA_IDX_VLD=0, L3_IF_VLD=1, SMAC_TRANS=0, IP_TTL_DEC=1)
 *      points at a per-flow MCE/ARB MC FIB group.  Membership changes on an
 *      already-offloaded bridge group update the MCE bitmap in-place without
 *      tearing down the L3FE Hash entry; hardware packet/byte counters and
 *      activity age feed back into mr_mfc stats so proxies do not expire
 *      active offloaded streams.
 */

#include <linux/debugfs.h>
#include <linux/etherdevice.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <linux/in.h>
#include <linux/in6.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/jiffies.h>
#include <linux/mroute.h>
#include <linux/mroute6.h>
#include <linux/mroute_base.h>
#include <linux/netdevice.h>
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <linux/rtnetlink.h>
#include <linux/seq_file.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/soc/realtek/rtl9617c-bridge.h>
#include <linux/spinlock.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <linux/workqueue.h>
#include <net/fib_notifier.h>
#include <net/ip.h>
#include <net/ipv6.h>
#include <net/net_namespace.h>
#include <net/pkt_cls.h>

#include "fe_priv.h"
#include "fe_mcast.h"
#include "fe_mcast_l3.h"
#include "rtl9617c_itu.h"

#define FE_MCAST_L3_PENDING	128
#define FE_MCAST_L3_MAX_FLOWS	256
#define FE_MCAST_L3_IDLE_SEC	30

struct rtl_fe_mcast_l3_vif {
	struct list_head list;
	u8 family;
	u32 tb_id;
	u16 vif_index;
	u16 vif_flags;
	int ifindex;
};

struct rtl_fe_mcast_l3_route {
	struct list_head list;
	u8 family;
	u32 tb_id;
	struct mr_mfc *mfc;
	u16 parent_vif;
	u16 minvif;
	u16 maxvif;
	u8 ttls[MAXVIFS];
	__be32 src4;
	__be32 dst4;
	struct in6_addr src6;
	struct in6_addr dst6;
	u32 offload_flows;
};

struct rtl_fe_mcast_l3_ev {
	struct list_head list;
	unsigned long event;
	u8 family;
	u32 tb_id;
	u16 vif_index;
	u16 vif_flags;
	int ifindex;
	struct mr_mfc *mfc;
};

struct rtl_fe_mcast_l3_pkt {
	u8 family;
	u8 proto;
	u16 sport;
	u16 dport;
	int in_ifindex;
	int out_ifindex;
	u32 src[4];
	u32 dst[4];
	u32 epoch;
	u32 pon_gem;
	u64 pon_generation;
	u8 pon_tags;
	struct rtl9617c_bridge_tag pon_tag[2];
	u8 dmac[ETH_ALEN];
};

struct rtl_fe_mcast_l3_meta {
	struct rtl_fe_mcast_l3_route *route;
	struct mr_mfc *mfc;
	u8 family;
	u8 proto;
	u16 sport;
	u16 dport;
	int in_ifindex;
	int out_ifindex;
	u32 src[4];
	u32 dst[4];
	u8 dmac[ETH_ALEN];
	u8 smac[ETH_ALEN];
	unsigned int mtu;
	u8 ports[RTL_FE_MCAST_MASK_BYTES];
	u8 in_vlan_cnt;
	u8 out_vlan_cnt;
	struct rtl_fe_vlan in_vlan[2];
	struct rtl_fe_vlan out_vlan[2];
	u32 pon_gem;
	u64 pon_generation;
	unsigned long last_hw_hit;
};

struct rtl_fe_mcast_l3_egress {
	struct net_device *out_dev;
	struct rtl_fe_port *first_port;
	u8 ports[RTL_FE_MCAST_MASK_BYTES];
	u8 vlan_cnt;
	struct rtl_fe_vlan vlan[2];
	u8 smac[ETH_ALEN];
	unsigned int mtu;
};

struct rtl_fe_mcast_l3 {
	struct rtl_fe *fe;
	struct delayed_work work;
	struct notifier_block fib_nb;
	struct notifier_block netdev_nb;
	struct nf_hook_ops hooks[2];
	spinlock_t ev_lock;
	struct list_head events;
	spinlock_t pkt_lock;
	unsigned int read;
	unsigned int write;
	struct rtl_fe_mcast_l3_pkt pending[FE_MCAST_L3_PENDING];
	struct list_head vifs;
	struct list_head routes;
	atomic_t route_count;
	atomic_t epoch;
	atomic_t flush;
	bool stopping;
	u64 learned;
	u64 updates;
	u64 rejects;
	u64 drops;
};

static bool rtl_fe_mcast_l3_port_test(const u8 ports[RTL_FE_MCAST_MASK_BYTES],
				      unsigned int port)
{
	return !!(ports[port / RTL_FE_MCAST_BITS_PER_BYTE] &
		  BIT(port % RTL_FE_MCAST_BITS_PER_BYTE));
}

static void rtl_fe_mcast_l3_port_set(u8 ports[RTL_FE_MCAST_MASK_BYTES],
				     unsigned int port)
{
	ports[port / RTL_FE_MCAST_BITS_PER_BYTE] |=
		BIT(port % RTL_FE_MCAST_BITS_PER_BYTE);
}

static bool rtl_fe_mcast_l3_mask_empty(const u8 ports[RTL_FE_MCAST_MASK_BYTES])
{
	unsigned int i;

	for (i = 0; i < RTL_FE_MCAST_MASK_BYTES; i++)
		if (ports[i])
			return false;
	return true;
}

static bool rtl_fe_mcast_l3_host_joined(struct net_device *brdev, const u8 *mac)
{
	struct netdev_hw_addr *ha;
	bool joined = false;

	if (!brdev)
		return false;
	netif_addr_lock_bh(brdev);
	netdev_for_each_mc_addr(ha, brdev) {
		if (ether_addr_equal(ha->addr, mac)) {
			joined = true;
			break;
		}
	}
	netif_addr_unlock_bh(brdev);
	return joined;
}

static struct net_device *
rtl_fe_mcast_l3_unwrap_vlans(struct net_device *dev, struct rtl_fe_vlan vlan[2],
			     u8 *count)
{
	u8 cnt = 0;
	int tpid;

	memset(vlan, 0, 2 * sizeof(*vlan));
	while (is_vlan_dev(dev)) {
		if (cnt == 2)
			return NULL;
		tpid = rtl_fe_vlan_tpid(vlan_dev_vlan_proto(dev));
		if (tpid < 0)
			return NULL;
		vlan[1] = vlan[0];
		vlan[0] = (struct rtl_fe_vlan){
			.vid = vlan_dev_vlan_id(dev),
			.tpid = tpid,
		};
		cnt++;
		dev = vlan_dev_real_dev(dev);
	}
	*count = cnt;
	return dev;
}

static bool rtl_fe_mcast_l3_vlans_equal(const struct rtl_fe_vlan a[2], u8 ca,
					const struct rtl_fe_vlan b[2], u8 cb)
{
	unsigned int i;

	if (ca != cb)
		return false;
	for (i = 0; i < ca; i++) {
		if (a[i].vid != b[i].vid || a[i].tpid != b[i].tpid)
			return false;
	}
	return true;
}

static bool rtl_fe_mcast_l3_port_ready(const struct rtl_fe_port *port)
{
	return port && !port->retired && port->bindings &&
	       tc_can_offload(port->netdev) &&
	       netif_running(port->netdev) && netif_carrier_ok(port->netdev) &&
	       (port->source != FE_SOURCE_PON || port->fe->pon_attached);
}

static struct rtl_fe_mcast_l3_vif *
rtl_fe_mcast_l3_vif_find(struct rtl_fe_mcast_l3 *l3, u8 family, u32 tb_id,
			 u16 vif_index)
{
	struct rtl_fe_mcast_l3_vif *vif;

	list_for_each_entry(vif, &l3->vifs, list) {
		if (vif->family == family && vif->tb_id == tb_id &&
		    vif->vif_index == vif_index)
			return vif;
	}
	return NULL;
}

static struct rtl_fe_mcast_l3_vif *
rtl_fe_mcast_l3_vif_by_ifindex(struct rtl_fe_mcast_l3 *l3, u8 family, u32 tb_id,
			       int ifindex)
{
	struct rtl_fe_mcast_l3_vif *vif;

	list_for_each_entry(vif, &l3->vifs, list) {
		if (vif->family == family && vif->tb_id == tb_id &&
		    vif->ifindex == ifindex)
			return vif;
	}
	return NULL;
}

static void rtl_fe_mcast_l3_route_copy_mfc(struct rtl_fe_mcast_l3_route *r,
					   u8 family, struct mr_mfc *mfc)
{
	r->parent_vif = mfc->mfc_parent;
	r->minvif = mfc->mfc_un.res.minvif;
	r->maxvif = min_t(int, mfc->mfc_un.res.maxvif, MAXVIFS);
	memcpy(r->ttls, mfc->mfc_un.res.ttls, sizeof(r->ttls));
	if (family == RTNL_FAMILY_IPMR) {
#ifdef CONFIG_IP_MROUTE
		struct mfc_cache *c = (struct mfc_cache *)mfc;

		r->src4 = c->mfc_origin;
		r->dst4 = c->mfc_mcastgrp;
#endif
	} else {
#ifdef CONFIG_IPV6_MROUTE
		struct mfc6_cache *c6 = (struct mfc6_cache *)mfc;

		r->src6 = c6->mf6c_origin;
		r->dst6 = c6->mf6c_mcastgrp;
#endif
	}
}

static struct rtl_fe_mcast_l3_route *
rtl_fe_mcast_l3_route_find_mfc(struct rtl_fe_mcast_l3 *l3, u8 family, u32 tb_id,
			       const struct mr_mfc *mfc)
{
	struct rtl_fe_mcast_l3_route *r;

	list_for_each_entry(r, &l3->routes, list) {
		if (r->family == family && r->tb_id == tb_id && r->mfc == mfc)
			return r;
	}
	return NULL;
}

static void rtl_fe_mcast_l3_detach_route_flows(struct rtl_fe *fe,
					       struct rtl_fe_mcast_l3_route *r)
{
	struct rtl_fe_flow *flow, *next;

	list_for_each_entry_safe(flow, next, &fe->mcast_l3_flows,
				 mcast_l3_list) {
		struct rtl_fe_mcast_l3_meta *meta = flow->mcast_l3_meta;

		if (!meta || meta->route != r)
			continue;
		meta->route = NULL;
		if (!flow->deleting)
			rtl_fe_delete(fe, flow);
	}
	r->offload_flows = 0;
	r->mfc->mfc_flags &= ~MFC_OFFLOAD;
}

static void rtl_fe_mcast_l3_process_event(struct rtl_fe_mcast_l3 *l3,
					  struct rtl_fe_mcast_l3_ev *ev)
{
	struct rtl_fe_mcast_l3_vif *vif;
	struct rtl_fe_mcast_l3_route *r;

	switch (ev->event) {
	case FIB_EVENT_VIF_ADD:
		vif = rtl_fe_mcast_l3_vif_find(l3, ev->family, ev->tb_id,
					       ev->vif_index);
		if (!vif) {
			vif = kzalloc(sizeof(*vif), GFP_KERNEL);
			if (!vif)
				break;
			vif->family = ev->family;
			vif->tb_id = ev->tb_id;
			vif->vif_index = ev->vif_index;
			list_add_tail(&vif->list, &l3->vifs);
		}
		vif->vif_flags = ev->vif_flags;
		vif->ifindex = ev->ifindex;
		break;

	case FIB_EVENT_VIF_DEL:
		vif = rtl_fe_mcast_l3_vif_find(l3, ev->family, ev->tb_id,
					       ev->vif_index);
		if (vif) {
			list_del(&vif->list);
			kfree(vif);
		}
		atomic_inc(&l3->epoch);
		break;

	case FIB_EVENT_ENTRY_ADD:
	case FIB_EVENT_ENTRY_REPLACE:
		if (!ev->mfc)
			break;
		r = rtl_fe_mcast_l3_route_find_mfc(l3, ev->family, ev->tb_id,
						   ev->mfc);
		if (r) {
			rtl_fe_mcast_l3_route_copy_mfc(r, ev->family, ev->mfc);
			mr_cache_put(ev->mfc);
			ev->mfc = NULL;
		} else {
			r = kzalloc(sizeof(*r), GFP_KERNEL);
			if (!r)
				break;
			r->family = ev->family;
			r->tb_id = ev->tb_id;
			r->mfc = ev->mfc;
			ev->mfc = NULL; /* ownership transferred to route */
			rtl_fe_mcast_l3_route_copy_mfc(r, ev->family, r->mfc);
			list_add_tail(&r->list, &l3->routes);
			atomic_inc(&l3->route_count);
		}
		break;

	case FIB_EVENT_ENTRY_DEL:
		if (!ev->mfc)
			break;
		r = rtl_fe_mcast_l3_route_find_mfc(l3, ev->family, ev->tb_id,
						   ev->mfc);
		if (r) {
			rtl_fe_mcast_l3_detach_route_flows(l3->fe, r);
			list_del(&r->list);
			atomic_dec(&l3->route_count);
			mr_cache_put(r->mfc);
			kfree(r);
		}
		break;
	}

	if (ev->mfc)
		mr_cache_put(ev->mfc);
	kfree(ev);
}

static struct rtl_fe_mcast_l3_route *
rtl_fe_mcast_l3_match_route(struct rtl_fe_mcast_l3 *l3,
			    const struct rtl_fe_mcast_l3_pkt *pkt)
{
	struct rtl_fe_mcast_l3_route *r, *wild = NULL;
	struct rtl_fe_mcast_l3_vif *in_vif;
	__be32 src4 = htonl(pkt->src[3]), dst4 = htonl(pkt->dst[3]);
	struct in6_addr src6, dst6;
	unsigned int i;

	if (pkt->family == RTNL_FAMILY_IP6MR) {
		for (i = 0; i < 4; i++) {
			src6.s6_addr32[i] = htonl(pkt->src[i]);
			dst6.s6_addr32[i] = htonl(pkt->dst[i]);
		}
	}

	list_for_each_entry(r, &l3->routes, list) {
		if (r->family != pkt->family)
			continue;
		if (pkt->family == RTNL_FAMILY_IPMR) {
			if (r->dst4 != dst4)
				continue;
			if (r->src4 == src4) {
				in_vif = rtl_fe_mcast_l3_vif_find(l3, r->family,
								  r->tb_id,
								  r->parent_vif);
				if (in_vif && in_vif->ifindex == pkt->in_ifindex)
					return r;
			} else if (r->src4 == htonl(INADDR_ANY) && !wild) {
				in_vif = rtl_fe_mcast_l3_vif_by_ifindex(l3,
									r->family,
									r->tb_id,
									pkt->in_ifindex);
				if (in_vif)
					wild = r;
			}
		} else {
			if (!ipv6_addr_equal(&r->dst6, &dst6))
				continue;
			if (ipv6_addr_equal(&r->src6, &src6)) {
				in_vif = rtl_fe_mcast_l3_vif_find(l3, r->family,
								  r->tb_id,
								  r->parent_vif);
				if (in_vif && in_vif->ifindex == pkt->in_ifindex)
					return r;
			} else if (ipv6_addr_any(&r->src6) && !wild) {
				in_vif = rtl_fe_mcast_l3_vif_by_ifindex(l3,
									r->family,
									r->tb_id,
									pkt->in_ifindex);
				if (in_vif)
					wild = r;
			}
		}
	}
	return wild;
}

static bool rtl_fe_mcast_l3_resolve_bridge(struct rtl_fe *fe,
					   struct net_device *brdev,
					   const u8 *dmac,
					   struct rtl_fe_port *in_port,
					   struct rtl_fe_mcast_l3_egress *eg)
{
	u8 mdb_ports[RTL_FE_MCAST_MASK_BYTES] = { };
	bool snooping, blocked = false, have_vlan = false;
	struct net_device *lower;
	struct list_head *iter;

	if (br_vlan_enabled(brdev))
		return false;
	if (rtl_fe_mcast_l3_host_joined(brdev, dmac))
		return false;

	snooping = br_multicast_enabled(brdev);
	if (snooping) {
		if (!rtl_fe_mcast_lookup_ports(fe, dev_net(brdev),
					       brdev->ifindex, dmac, 0,
					       mdb_ports, &blocked))
			return false;
		if (blocked)
			return false;
	}

	netdev_for_each_lower_dev(brdev, lower, iter) {
		struct rtl_fe_vlan lv[2];
		struct net_device *real;
		struct rtl_fe_port *p;
		u8 lcnt = 0;

		if (!netif_running(lower) || !netif_carrier_ok(lower) ||
		    br_port_get_stp_state(lower) != BR_STATE_FORWARDING)
			continue;

		real = rtl_fe_mcast_l3_unwrap_vlans(lower, lv, &lcnt);
		p = real ? rtl_fe_port_find(fe, real) : NULL;

		/* With snooping, non-hw MDB members already block joined
		 * software ports.  Ignore unrelated lowers only in this mode.
		 * Flooding requires every forwarding lower to support
		 * replication.
		 */
		if (snooping && (!p || p->source >= RTL_FE_MCAST_PORTS ||
				 !rtl_fe_mcast_l3_port_test(mdb_ports, p->source)))
			continue;

		if (!rtl_fe_mcast_can_replicate(p) || p == in_port ||
		    !rtl_fe_mcast_l3_port_ready(p))
			return false;
		if (fe->itu_netdev && p->netdev == fe->itu_netdev)
			return false;

		if (!have_vlan) {
			memcpy(eg->vlan, lv, sizeof(eg->vlan));
			eg->vlan_cnt = lcnt;
			have_vlan = true;
		} else if (!rtl_fe_mcast_l3_vlans_equal(eg->vlan, eg->vlan_cnt,
							 lv, lcnt)) {
			return false;
		}

		if (!eg->first_port)
			eg->first_port = p;
		rtl_fe_mcast_l3_port_set(eg->ports, p->source);
	}

	return !rtl_fe_mcast_l3_mask_empty(eg->ports) && eg->first_port;
}

static bool rtl_fe_mcast_l3_resolve_egress(struct rtl_fe_mcast_l3 *l3,
					   struct rtl_fe_mcast_l3_route *r,
					   int in_ifindex,
					   struct rtl_fe_port *in_port,
					   const u8 *dmac,
					   struct rtl_fe_mcast_l3_egress *eg)
{
	struct rtl_fe *fe = l3->fe;
	struct rtl_fe_mcast_l3_vif *vif;
	struct net_device *out_dev = NULL;
	unsigned int ct, oif_count = 0;

	memset(eg, 0, sizeof(*eg));
	for (ct = r->minvif; ct < r->maxvif && ct < MAXVIFS; ct++) {
		if (r->ttls[ct] >= 255)
			continue;
		/* Custom TTL thresholds > 1 cannot be enforced by TTL-1 alone. */
		if (r->ttls[ct] > 1)
			return false;
		vif = rtl_fe_mcast_l3_vif_find(l3, r->family, r->tb_id, ct);
		if (!vif || !vif->ifindex)
			return false;
		if (vif->ifindex == in_ifindex)
			continue;
		if (vif->vif_flags & (VIFF_TUNNEL | VIFF_REGISTER))
			return false;
		out_dev = __dev_get_by_index(&init_net, vif->ifindex);
		if (!out_dev || !netif_running(out_dev) ||
		    !netif_carrier_ok(out_dev))
			return false;
		oif_count++;
		/* Single egress L3 interface per flow keeps SMAC/MTU/VLAN uniform. */
		if (oif_count > 1)
			return false;
	}
	if (!out_dev)
		return false;

	eg->out_dev = out_dev;
	eg->mtu = out_dev->mtu;
	ether_addr_copy(eg->smac, out_dev->dev_addr);
	if (!is_valid_ether_addr(eg->smac) || !eg->mtu || eg->mtu > 0x3fff)
		return false;

	if (netif_is_bridge_master(out_dev))
		return rtl_fe_mcast_l3_resolve_bridge(fe, out_dev, dmac,
						      in_port, eg);

	{
		struct net_device *real;
		struct rtl_fe_port *p;

		real = rtl_fe_mcast_l3_unwrap_vlans(out_dev, eg->vlan,
						    &eg->vlan_cnt);
		p = real ? rtl_fe_port_find(fe, real) : NULL;
		if (!rtl_fe_mcast_can_replicate(p) || p == in_port ||
		    !rtl_fe_mcast_l3_port_ready(p))
			return false;
		if (fe->itu_netdev && p->netdev == fe->itu_netdev)
			return false;
		eg->first_port = p;
		rtl_fe_mcast_l3_port_set(eg->ports, p->source);
		return true;
	}
}

static bool rtl_fe_mcast_l3_known(struct rtl_fe *fe,
				  const struct rtl_fe_mcast_l3_pkt *pkt)
{
	struct rtl_fe_flow *flow;

	list_for_each_entry(flow, &fe->mcast_l3_flows, mcast_l3_list) {
		struct rtl_fe_mcast_l3_meta *meta = flow->mcast_l3_meta;

		if (!meta || flow->deleting)
			continue;
		if (meta->family == pkt->family &&
		    meta->proto == pkt->proto &&
		    meta->sport == pkt->sport &&
		    meta->dport == pkt->dport &&
		    meta->in_ifindex == pkt->in_ifindex &&
		    !memcmp(meta->src, pkt->src, sizeof(meta->src)) &&
		    !memcmp(meta->dst, pkt->dst, sizeof(meta->dst)))
			return true;
	}
	return false;
}

static int rtl_fe_mcast_l3_learn(struct rtl_fe_mcast_l3 *l3,
				 const struct rtl_fe_mcast_l3_pkt *pkt)
{
	struct rtl_fe *fe = l3->fe;
	struct rtl_fe_mcast_l3_route *r;
	struct rtl_fe_mcast_l3_egress eg;
	struct rtl_fe_mcast_l3_meta *meta;
	struct net_device *in_dev, *in_real;
	struct rtl_fe_port *in_port;
	struct rtl_fe_vlan in_vlan[2];
	struct rtl_fe_rule data = { };
	struct rtl_fe_flow *flow = NULL;
	u8 in_vlan_cnt = 0;
	u16 mcgid = RTL_FE_MCAST_NONE, hw_index = RTL_FE_MCAST_NONE;
	unsigned int active_flows = 0;
	int ret;

	if (!rtl_fe_mcast_hw_enabled() || !fe->enabled || !fe->mcast ||
	    pkt->epoch != (u32)atomic_read(&l3->epoch))
		return -EAGAIN;

	if (rtl_fe_mcast_l3_known(fe, pkt))
		return 0;

	list_for_each_entry(flow, &fe->mcast_l3_flows, mcast_l3_list)
		active_flows++;
	if (active_flows >= FE_MCAST_L3_MAX_FLOWS) {
		l3->drops++;
		return -ENOSPC;
	}

	r = rtl_fe_mcast_l3_match_route(l3, pkt);
	if (!r) {
		l3->rejects++;
		return -ENOENT;
	}

	in_dev = __dev_get_by_index(&init_net, pkt->in_ifindex);
	if (!in_dev || !netif_running(in_dev) || !netif_carrier_ok(in_dev)) {
		l3->rejects++;
		return -ENOENT;
	}
	in_real = rtl_fe_mcast_l3_unwrap_vlans(in_dev, in_vlan, &in_vlan_cnt);
	in_port = in_real ? rtl_fe_port_find(fe, in_real) : NULL;
	if (!rtl_fe_mcast_l3_port_ready(in_port)) {
		l3->rejects++;
		return -EOPNOTSUPP;
	}

	if (!rtl_fe_mcast_l3_resolve_egress(l3, r, pkt->in_ifindex, in_port,
					    pkt->dmac, &eg)) {
		l3->rejects++;
		return -EOPNOTSUPP;
	}
	if (eg.out_dev->ifindex != pkt->out_ifindex) {
		l3->rejects++;
		return -ENOENT;
	}

	ret = rtl_fe_mcast_alloc(fe, &mcgid);
	if (ret) {
		l3->rejects++;
		return ret;
	}
	ret = rtl_fe_mcast_program_ports(fe, mcgid, eg.ports, &hw_index);
	if (ret || hw_index == RTL_FE_MCAST_NONE) {
		rtl_fe_mcast_free(fe, mcgid);
		l3->rejects++;
		return ret ?: -EIO;
	}

	data.kind = pkt->family == RTNL_FAMILY_IP6MR ? RTL_FE_RULE_IPV6 :
						       RTL_FE_RULE_IPV4;
	data.input = in_port;
	data.output = eg.first_port;
	data.protocol = pkt->proto;
	data.key = (struct rtl_fe_key){
		.source_port = pkt->sport,
		.destination_port = pkt->dport,
		.protocol = pkt->proto,
		.ingress = in_port->source,
		.llid = in_port->llid,
		.mask = in_port->wifi_id ? RTL_FE_MASK_WIFI_L3 : RTL_FE_MASK_L3,
	};
	memcpy(data.key.source, pkt->src, sizeof(data.key.source));
	memcpy(data.key.destination, pkt->dst, sizeof(data.key.destination));
	data.vlan_count = in_vlan_cnt;
	memcpy(data.vlan, in_vlan, sizeof(data.vlan));

	data.action = (struct rtl_fe_action){
		.bridge = 0,
		.mcast = true,
		.destination = hw_index,
		.deep_queue = 0,
		.check_mask = data.key.mask,
		.vlan_set = !rtl_fe_mcast_l3_vlans_equal(in_vlan, in_vlan_cnt,
							 eg.vlan, eg.vlan_cnt),
		.vlan_count = eg.vlan_cnt,
	};
	memcpy(data.action.vlan, eg.vlan, sizeof(data.action.vlan));
	ether_addr_copy(data.source, eg.smac);
	ether_addr_copy(data.destination, pkt->dmac);
	data.mtu = eg.mtu;
	data.ethernet_bytes = ETH_HLEN + VLAN_HLEN * eg.vlan_cnt;
	if (in_dev != in_real) {
		data.in_acct.count = 1;
		data.in_acct.devs[0].ifindex = in_dev->ifindex;
		data.in_acct.devs[0].trim = ETH_HLEN + VLAN_HLEN * in_vlan_cnt;
	}
	if (eg.out_dev && eg.out_dev != eg.first_port->netdev) {
		data.out_acct.count = 1;
		data.out_acct.devs[0].ifindex = eg.out_dev->ifindex;
		data.out_acct.devs[0].trim = is_vlan_dev(eg.out_dev) ?
					     VLAN_HLEN * eg.vlan_cnt : 0;
	}

	if (fe->itu_netdev && in_port->netdev == fe->itu_netdev && pkt->pon_gem) {
		ret = rtl_fe_itu_mcast_downstream(&data, pkt->pon_gem,
						  pkt->pon_generation,
						  pkt->pon_tags, pkt->pon_tag);
		if (!ret) {
			data.action.vlan_set = !rtl_fe_mcast_l3_vlans_equal(
				data.vlan, data.vlan_count,
				eg.vlan, eg.vlan_cnt);
			if (data.in_acct.count)
				data.in_acct.devs[0].trim =
					ETH_HLEN + VLAN_HLEN * data.vlan_count;
		}
	} else {
		ret = rtl_fe_itu_rule(&data);
	}
	if (ret) {
		rtl_fe_mcast_free(fe, mcgid);
		l3->rejects++;
		return ret;
	}

	meta = kzalloc(sizeof(*meta), GFP_KERNEL);
	if (!meta) {
		rtl_fe_mcast_free(fe, mcgid);
		return -ENOMEM;
	}

	flow = NULL;
	ret = rtl_fe_install(in_port, &data, 0, &flow);
	if (ret) {
		kfree(meta);
		rtl_fe_mcast_free(fe, mcgid);
		l3->rejects++;
		return ret;
	}

	meta->route = r;
	meta->mfc = r->mfc;
	mr_cache_hold(meta->mfc);
	meta->family = pkt->family;
	meta->proto = pkt->proto;
	meta->sport = pkt->sport;
	meta->dport = pkt->dport;
	meta->in_ifindex = pkt->in_ifindex;
	meta->out_ifindex = pkt->out_ifindex;
	memcpy(meta->src, pkt->src, sizeof(meta->src));
	memcpy(meta->dst, pkt->dst, sizeof(meta->dst));
	ether_addr_copy(meta->dmac, pkt->dmac);
	ether_addr_copy(meta->smac, eg.smac);
	meta->mtu = eg.mtu;
	memcpy(meta->ports, eg.ports, sizeof(meta->ports));
	meta->in_vlan_cnt = in_vlan_cnt;
	meta->out_vlan_cnt = eg.vlan_cnt;
	memcpy(meta->in_vlan, in_vlan, sizeof(meta->in_vlan));
	memcpy(meta->out_vlan, eg.vlan, sizeof(meta->out_vlan));
	meta->pon_gem = pkt->pon_gem;
	meta->pon_generation = pkt->pon_generation;
	meta->last_hw_hit = jiffies;

	flow->mcast = true;
	flow->mcast_l3 = true;
	flow->mcast_mcgid = mcgid;
	flow->mcast_hw_index = hw_index;
	flow->mcast_l3_meta = meta;
	list_add_tail(&flow->mcast_l3_list, &fe->mcast_l3_flows);

	r->offload_flows++;
	r->mfc->mfc_flags |= MFC_OFFLOAD;
	l3->learned++;
	return 0;
}

static void rtl_fe_mcast_l3_sync_stats(struct rtl_fe *fe,
				       struct rtl_fe_flow *flow,
				       struct rtl_fe_mcast_l3_meta *meta)
{
	u32 words[RTL_FE_COUNTER_WORDS], packets, packet_delta;
	unsigned int age = 0;
	u64 bytes, byte_delta, ip_bytes;

	if (!flow->published)
		return;

	if (!rtl_fe_age_read(fe, flow->hash_index, &age) && age > 1) {
		rtl_fe_age_write(fe, flow->hash_index, 1);
		flow->lastused = jiffies;
		meta->last_hw_hit = jiffies;
	}

	if (flow->counted) {
		if (rtl_fe_counter_read(fe, flow->counter, words))
			return;
		bytes = ((u64)words[1] << 32) | words[0];
		packets = words[2] + words[3];
		packet_delta = packets - flow->packets;
		byte_delta = bytes - flow->bytes;
		flow->packets = packets;
		flow->bytes = bytes;
		if (packet_delta) {
			u64 l2_bytes = (u64)packet_delta * flow->ethernet_bytes;

			ip_bytes = byte_delta > l2_bytes ?
				   byte_delta - l2_bytes : byte_delta;
			flow->lastused = jiffies;
			meta->last_hw_hit = jiffies;
			atomic_long_add(packet_delta,
					&meta->mfc->mfc_un.res.pkt);
			atomic_long_add(ip_bytes,
					&meta->mfc->mfc_un.res.bytes);
			WRITE_ONCE(meta->mfc->mfc_un.res.lastuse, jiffies);
		}
	} else if (age > 1) {
		/* Shared EIF slot has no exclusive counter; nudge MFC pkt/lastuse
		 * once per active second so proxies polling SIOCGETSGCNT keep the
		 * route alive while offloaded.
		 */
		atomic_long_inc(&meta->mfc->mfc_un.res.pkt);
		WRITE_ONCE(meta->mfc->mfc_un.res.lastuse, jiffies);
	}
}

static void rtl_fe_mcast_l3_reconcile(struct rtl_fe_mcast_l3 *l3,
				      struct rtl_fe_flow *flow, bool flush)
{
	struct rtl_fe *fe = l3->fe;
	struct rtl_fe_mcast_l3_meta *meta = flow->mcast_l3_meta;
	struct rtl_fe_mcast_l3_egress eg;
	struct net_device *in_dev, *in_real;
	struct rtl_fe_port *in_port;
	struct rtl_fe_vlan in_vlan[2];
	u8 in_vlan_cnt = 0;

	if (flow->deleting || !meta || !meta->route || flush ||
	    !rtl_fe_mcast_hw_enabled() || !fe->enabled ||
	    flow->input->retired || flow->output->retired ||
	    (meta->pon_gem &&
	     (!fe->itu_paths || meta->pon_generation != fe->itu_paths->generation))) {
		rtl_fe_delete(fe, flow);
		return;
	}

	rtl_fe_mcast_l3_sync_stats(fe, flow, meta);

	if (time_after(jiffies, meta->last_hw_hit + FE_MCAST_L3_IDLE_SEC * HZ)) {
		rtl_fe_delete(fe, flow);
		return;
	}

	in_dev = __dev_get_by_index(&init_net, meta->in_ifindex);
	if (!in_dev || !netif_running(in_dev) || !netif_carrier_ok(in_dev)) {
		rtl_fe_delete(fe, flow);
		return;
	}
	in_real = rtl_fe_mcast_l3_unwrap_vlans(in_dev, in_vlan, &in_vlan_cnt);
	in_port = in_real ? rtl_fe_port_find(fe, in_real) : NULL;
	if (!rtl_fe_mcast_l3_port_ready(in_port) || in_port != flow->input ||
	    !rtl_fe_mcast_l3_vlans_equal(in_vlan, in_vlan_cnt,
					 meta->in_vlan, meta->in_vlan_cnt)) {
		rtl_fe_delete(fe, flow);
		return;
	}

	if (!rtl_fe_mcast_l3_resolve_egress(l3, meta->route, meta->in_ifindex,
					    in_port, meta->dmac, &eg)) {
		rtl_fe_delete(fe, flow);
		return;
	}

	if (eg.out_dev->ifindex != meta->out_ifindex ||
	    !ether_addr_equal(eg.smac, meta->smac) ||
	    eg.mtu != meta->mtu ||
	    !rtl_fe_mcast_l3_vlans_equal(eg.vlan, eg.vlan_cnt,
					 meta->out_vlan, meta->out_vlan_cnt)) {
		rtl_fe_delete(fe, flow);
		return;
	}

	if (memcmp(eg.ports, meta->ports, sizeof(eg.ports))) {
		u16 new_hw = RTL_FE_MCAST_NONE;

		if (rtl_fe_mcast_program_ports(fe, flow->mcast_mcgid,
					       eg.ports, &new_hw) ||
		    new_hw != flow->mcast_hw_index) {
			rtl_fe_delete(fe, flow);
			return;
		}
		memcpy(meta->ports, eg.ports, sizeof(meta->ports));
		l3->updates++;
	}
}

static void rtl_fe_mcast_l3_work(struct work_struct *work)
{
	struct rtl_fe_mcast_l3 *l3 = container_of(to_delayed_work(work),
						  struct rtl_fe_mcast_l3, work);
	struct rtl_fe *fe = l3->fe;
	bool flush = atomic_xchg(&l3->flush, 0);
	unsigned int budget = FE_MCAST_L3_PENDING;
	struct rtl_fe_flow *flow, *next;
	LIST_HEAD(local_ev);
	struct rtl_fe_mcast_l3_ev *ev, *ev_next;
	bool active = false;

	spin_lock_bh(&l3->ev_lock);
	list_splice_init(&l3->events, &local_ev);
	spin_unlock_bh(&l3->ev_lock);

	rtnl_lock();
	mutex_lock(&fe->lock);

	list_for_each_entry_safe(ev, ev_next, &local_ev, list) {
		list_del(&ev->list);
		rtl_fe_mcast_l3_process_event(l3, ev);
	}

	list_for_each_entry_safe(flow, next, &fe->mcast_l3_flows,
				 mcast_l3_list) {
		rtl_fe_mcast_l3_reconcile(l3, flow, flush);
	}

	while (budget--) {
		struct rtl_fe_mcast_l3_pkt pkt;

		spin_lock_bh(&l3->pkt_lock);
		if (l3->read == l3->write) {
			spin_unlock_bh(&l3->pkt_lock);
			break;
		}
		pkt = l3->pending[l3->read];
		l3->read = (l3->read + 1) % FE_MCAST_L3_PENDING;
		spin_unlock_bh(&l3->pkt_lock);

		rtl_fe_mcast_l3_learn(l3, &pkt);
	}

	list_for_each_entry(flow, &fe->mcast_l3_flows, mcast_l3_list) {
		if (flow->published && !flow->deleting) {
			active = true;
			break;
		}
	}

	mutex_unlock(&fe->lock);
	rtnl_unlock();

	if (active && !READ_ONCE(l3->stopping))
		queue_delayed_work(system_wq, &l3->work, HZ);
}

static void rtl_fe_mcast_l3_enqueue_pkt(struct rtl_fe_mcast_l3 *l3,
					const struct rtl_fe_mcast_l3_pkt *pkt)
{
	unsigned int next, prev;

	spin_lock_bh(&l3->pkt_lock);
	if (l3->read != l3->write) {
		prev = (l3->write + FE_MCAST_L3_PENDING - 1) %
		       FE_MCAST_L3_PENDING;
		if (!memcmp(&l3->pending[prev], pkt, sizeof(*pkt))) {
			spin_unlock_bh(&l3->pkt_lock);
			return;
		}
	}
	next = (l3->write + 1) % FE_MCAST_L3_PENDING;
	if (next != l3->read) {
		l3->pending[l3->write] = *pkt;
		l3->write = next;
	}
	spin_unlock_bh(&l3->pkt_lock);
	mod_delayed_work(system_wq, &l3->work, 0);
}

static bool rtl_fe_mcast_l3_extract_ports(struct sk_buff *skb,
					  unsigned int l4_off, u8 proto,
					  u16 *sport, u16 *dport)
{
	__be16 ports[2];
	const __be16 *p;

	if (proto != IPPROTO_UDP && proto != IPPROTO_TCP)
		return false;
	p = skb_header_pointer(skb, l4_off, sizeof(ports), ports);
	if (!p)
		return false;
	*sport = ntohs(p[0]);
	*dport = ntohs(p[1]);
	return true;
}

static unsigned int rtl_fe_mcast_l3_hook_v4(void *priv, struct sk_buff *skb,
					    const struct nf_hook_state *state)
{
#ifdef CONFIG_IP_MROUTE
	struct rtl_fe_mcast_l3 *l3 = priv;
	struct rtl_fe_mcast_l3_pkt pkt = { };
	const struct rtl9617c_bridge_frame *ext;
	const struct iphdr *iph;

	if (!rtl_fe_mcast_hw_enabled() || !rtl_fe_is_enabled(l3->fe) ||
	    !rtl_fe_has_bindings(l3->fe) || !atomic_read(&l3->route_count))
		return NF_ACCEPT;
	if (!state->in || !state->out || skb_is_gso(skb) ||
	    skb_vlan_tag_present(skb) || !(IPCB(skb)->flags & IPSKB_FORWARDED))
		return NF_ACCEPT;
	if (!pskb_may_pull(skb, sizeof(*iph)))
		return NF_ACCEPT;

	iph = ip_hdr(skb);
	if (iph->ihl != 5 || ip_is_fragment(iph) || iph->ttl < 1 ||
	    !ipv4_is_multicast(iph->daddr) ||
	    ipv4_is_local_multicast(iph->daddr))
		return NF_ACCEPT;

	if (!rtl_fe_mcast_l3_extract_ports(skb, iph->ihl * 4, iph->protocol,
					   &pkt.sport, &pkt.dport))
		return NF_ACCEPT;

	pkt.family = RTNL_FAMILY_IPMR;
	pkt.proto = iph->protocol;
	pkt.in_ifindex = state->in->ifindex;
	pkt.out_ifindex = state->out->ifindex;
	pkt.src[3] = ntohl(iph->saddr);
	pkt.dst[3] = ntohl(iph->daddr);
	pkt.epoch = atomic_read(&l3->epoch);
	ip_eth_mc_map(iph->daddr, pkt.dmac);

	ext = skb_ext_find(skb, SKB_EXT_RTL9617C_BRIDGE);
	if (ext && ext->pon_gem) {
		pkt.pon_gem = ext->pon_gem;
		pkt.pon_generation = ext->pon_generation;
		pkt.pon_tags = min_t(u8, ext->tags, 2);
		memcpy(pkt.pon_tag, ext->tag, sizeof(pkt.pon_tag));
	}

	rtl_fe_mcast_l3_enqueue_pkt(l3, &pkt);
#endif
	return NF_ACCEPT;
}

static unsigned int rtl_fe_mcast_l3_hook_v6(void *priv, struct sk_buff *skb,
					    const struct nf_hook_state *state)
{
#ifdef CONFIG_IPV6_MROUTE
	struct rtl_fe_mcast_l3 *l3 = priv;
	struct rtl_fe_mcast_l3_pkt pkt = { };
	const struct rtl9617c_bridge_frame *ext;
	const struct ipv6hdr *ip6h;
	unsigned int i;

	if (!rtl_fe_mcast_hw_enabled() || !rtl_fe_is_enabled(l3->fe) ||
	    !rtl_fe_has_bindings(l3->fe) || !atomic_read(&l3->route_count))
		return NF_ACCEPT;
	if (!state->in || !state->out || skb_is_gso(skb) ||
	    skb_vlan_tag_present(skb) ||
	    !(IP6CB(skb)->flags & IP6SKB_FORWARDED))
		return NF_ACCEPT;
	if (!pskb_may_pull(skb, sizeof(*ip6h)))
		return NF_ACCEPT;

	ip6h = ipv6_hdr(skb);
	if (ip6h->hop_limit < 1 || !ipv6_addr_is_multicast(&ip6h->daddr) ||
	    ipv6_addr_scope(&ip6h->daddr) <= IPV6_ADDR_SCOPE_LINKLOCAL)
		return NF_ACCEPT;

	if (!rtl_fe_mcast_l3_extract_ports(skb, sizeof(*ip6h), ip6h->nexthdr,
					   &pkt.sport, &pkt.dport))
		return NF_ACCEPT;

	pkt.family = RTNL_FAMILY_IP6MR;
	pkt.proto = ip6h->nexthdr;
	pkt.in_ifindex = state->in->ifindex;
	pkt.out_ifindex = state->out->ifindex;
	for (i = 0; i < 4; i++) {
		pkt.src[i] = ntohl(ip6h->saddr.s6_addr32[i]);
		pkt.dst[i] = ntohl(ip6h->daddr.s6_addr32[i]);
	}
	pkt.epoch = atomic_read(&l3->epoch);
	ipv6_eth_mc_map(&ip6h->daddr, pkt.dmac);

	ext = skb_ext_find(skb, SKB_EXT_RTL9617C_BRIDGE);
	if (ext && ext->pon_gem) {
		pkt.pon_gem = ext->pon_gem;
		pkt.pon_generation = ext->pon_generation;
		pkt.pon_tags = min_t(u8, ext->tags, 2);
		memcpy(pkt.pon_tag, ext->tag, sizeof(pkt.pon_tag));
	}

	rtl_fe_mcast_l3_enqueue_pkt(l3, &pkt);
#endif
	return NF_ACCEPT;
}

static int rtl_fe_mcast_l3_fib_event(struct notifier_block *nb,
				     unsigned long event, void *ptr)
{
	struct rtl_fe_mcast_l3 *l3 = container_of(nb, struct rtl_fe_mcast_l3,
						  fib_nb);
	struct fib_notifier_info *info = ptr;
	struct rtl_fe_mcast_l3_ev *ev;

	if (READ_ONCE(l3->stopping))
		return NOTIFY_DONE;
	if (info->family != RTNL_FAMILY_IPMR &&
	    info->family != RTNL_FAMILY_IP6MR)
		return NOTIFY_DONE;

	switch (event) {
	case FIB_EVENT_VIF_ADD:
	case FIB_EVENT_VIF_DEL:
	case FIB_EVENT_ENTRY_ADD:
	case FIB_EVENT_ENTRY_REPLACE:
	case FIB_EVENT_ENTRY_DEL:
		break;
	default:
		return NOTIFY_DONE;
	}

	ev = kzalloc(sizeof(*ev), GFP_ATOMIC);
	if (!ev)
		return NOTIFY_DONE;

	ev->event = event;
	ev->family = info->family;
	if (event == FIB_EVENT_VIF_ADD || event == FIB_EVENT_VIF_DEL) {
		struct vif_entry_notifier_info *ven = ptr;

		ev->tb_id = ven->tb_id;
		ev->vif_index = ven->vif_index;
		ev->vif_flags = ven->vif_flags;
		ev->ifindex = ven->dev ? ven->dev->ifindex : 0;
	} else {
		struct mfc_entry_notifier_info *men = ptr;

		if (!men->mfc) {
			kfree(ev);
			return NOTIFY_DONE;
		}
		ev->tb_id = men->tb_id;
		ev->mfc = men->mfc;
		mr_cache_hold(ev->mfc);
	}

	spin_lock_bh(&l3->ev_lock);
	list_add_tail(&ev->list, &l3->events);
	spin_unlock_bh(&l3->ev_lock);
	mod_delayed_work(system_wq, &l3->work, 0);
	return NOTIFY_DONE;
}

static void rtl_fe_mcast_l3_fib_aborted(struct notifier_block *nb)
{
	struct rtl_fe_mcast_l3 *l3 = container_of(nb, struct rtl_fe_mcast_l3,
						  fib_nb);

	rtl_fe_mcast_l3_invalidate(l3->fe, true);
}

static int rtl_fe_mcast_l3_netdev_event(struct notifier_block *nb,
					unsigned long event, void *ptr)
{
	struct rtl_fe_mcast_l3 *l3 = container_of(nb, struct rtl_fe_mcast_l3,
						  netdev_nb);

	switch (event) {
	case NETDEV_DOWN:
	case NETDEV_UP:
	case NETDEV_CHANGE:
	case NETDEV_CHANGEUPPER:
	case NETDEV_PRECHANGEUPPER:
	case NETDEV_CHANGEINFODATA:
	case NETDEV_CHANGEADDR:
	case NETDEV_CHANGEMTU:
	case NETDEV_UNREGISTER:
		rtl_fe_mcast_l3_invalidate(l3->fe, event == NETDEV_UNREGISTER);
		break;
	}
	return NOTIFY_DONE;
}

void rtl_fe_mcast_l3_invalidate(struct rtl_fe *fe, bool flush)
{
	struct rtl_fe_mcast_l3 *l3;

	if (!fe || !fe->mcast_l3)
		return;
	l3 = fe->mcast_l3;
	if (READ_ONCE(l3->stopping))
		return;
	atomic_inc(&l3->epoch);
	if (flush)
		atomic_set(&l3->flush, 1);
	mod_delayed_work(system_wq, &l3->work, 0);
}

/* Called under fe->lock from rtl_fe_delete(). */
void rtl_fe_mcast_l3_flow_removed(struct rtl_fe *fe, struct rtl_fe_flow *flow)
{
	struct rtl_fe_mcast_l3_meta *meta = flow->mcast_l3_meta;

	flow->mcast_l3_meta = NULL;
	flow->mcast_l3 = false;
	list_del_init(&flow->mcast_l3_list);

	if (flow->mcast_mcgid != RTL_FE_MCAST_NONE) {
		rtl_fe_mcast_free(fe, flow->mcast_mcgid);
		flow->mcast_mcgid = RTL_FE_MCAST_NONE;
	}

	if (meta) {
		if (meta->route && meta->route->offload_flows) {
			if (--meta->route->offload_flows == 0)
				meta->mfc->mfc_flags &= ~MFC_OFFLOAD;
		}
		if (meta->mfc)
			mr_cache_put(meta->mfc);
		kfree(meta);
	}
}

static int rtl_fe_mcast_l3_show(struct seq_file *s, void *unused)
{
	struct rtl_fe *fe = s->private;
	struct rtl_fe_mcast_l3 *l3 = fe->mcast_l3;
	struct rtl_fe_mcast_l3_vif *vif;
	struct rtl_fe_mcast_l3_route *r;
	struct rtl_fe_flow *flow;
	unsigned int i;

	if (!l3)
		return -ENODEV;

	rtnl_lock();
	mutex_lock(&fe->lock);
	seq_printf(s, "enabled=%u mcast_hw=%u routes=%d learned=%llu updates=%llu rejects=%llu drops=%llu\n",
		   fe->enabled, rtl_fe_mcast_hw_enabled(),
		   atomic_read(&l3->route_count), l3->learned, l3->updates,
		   l3->rejects, l3->drops);

	list_for_each_entry(vif, &l3->vifs, list) {
		struct net_device *dev = __dev_get_by_index(&init_net,
							    vif->ifindex);

		seq_printf(s, "vif %s tb=%u idx=%u ifindex=%d dev=%s flags=0x%x\n",
			   vif->family == RTNL_FAMILY_IP6MR ? "v6" : "v4",
			   vif->tb_id, vif->vif_index, vif->ifindex,
			   dev ? dev->name : "(gone)", vif->vif_flags);
	}

	list_for_each_entry(r, &l3->routes, list) {
		if (r->family == RTNL_FAMILY_IPMR)
			seq_printf(s, "mfc v4 tb=%u src=%pI4 dst=%pI4 parent=%u offload=%u pkt=%ld bytes=%ld oifs=",
				   r->tb_id, &r->src4, &r->dst4, r->parent_vif,
				   r->offload_flows,
				   atomic_long_read(&r->mfc->mfc_un.res.pkt),
				   atomic_long_read(&r->mfc->mfc_un.res.bytes));
		else
			seq_printf(s, "mfc v6 tb=%u src=%pI6c dst=%pI6c parent=%u offload=%u pkt=%ld bytes=%ld oifs=",
				   r->tb_id, &r->src6, &r->dst6, r->parent_vif,
				   r->offload_flows,
				   atomic_long_read(&r->mfc->mfc_un.res.pkt),
				   atomic_long_read(&r->mfc->mfc_un.res.bytes));
		for (i = r->minvif; i < r->maxvif && i < MAXVIFS; i++) {
			if (r->ttls[i] < 255)
				seq_printf(s, "%u(ttl=%u) ", i, r->ttls[i]);
		}
		seq_putc(s, '\n');
	}

	list_for_each_entry(flow, &fe->mcast_l3_flows, mcast_l3_list) {
		struct rtl_fe_mcast_l3_meta *meta = flow->mcast_l3_meta;
		struct net_device *indev, *outdev;

		if (!meta)
			continue;
		indev = __dev_get_by_index(&init_net, meta->in_ifindex);
		outdev = __dev_get_by_index(&init_net, meta->out_ifindex);
		if (meta->family == RTNL_FAMILY_IPMR) {
			__be32 s4 = htonl(meta->src[3]);
			__be32 d4 = htonl(meta->dst[3]);

			seq_printf(s, "flow v4 %pI4:%u -> %pI4:%u proto=%u",
				   &s4, meta->sport, &d4, meta->dport,
				   meta->proto);
		} else {
			struct in6_addr s6, d6;

			for (i = 0; i < 4; i++) {
				s6.s6_addr32[i] = htonl(meta->src[i]);
				d6.s6_addr32[i] = htonl(meta->dst[i]);
			}
			seq_printf(s, "flow v6 [%pI6c]:%u -> [%pI6c]:%u proto=%u",
				   &s6, meta->sport, &d6, meta->dport,
				   meta->proto);
		}
		seq_printf(s, " in=%s out=%s smac=%pM hash=%u counter=%u(%u) mcgid=%u mce=%u pkts=%u bytes=%llu ports=",
			   indev ? indev->name : "(gone)",
			   outdev ? outdev->name : "(gone)",
			   meta->smac, flow->hash_index, flow->counter,
			   flow->counted, flow->mcast_mcgid,
			   flow->mcast_hw_index, flow->packets, flow->bytes);
		for (i = 0; i < RTL_FE_MCAST_MASK_BYTES; i++)
			seq_printf(s, "%02x", meta->ports[i]);
		seq_putc(s, '\n');
	}

	mutex_unlock(&fe->lock);
	rtnl_unlock();
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(rtl_fe_mcast_l3);

void rtl_fe_mcast_l3_debugfs_init(struct rtl_fe *fe)
{
	if (!fe || !fe->mcast_l3 || !fe->debugfs)
		return;
	debugfs_create_file("mcast_l3", 0400, fe->debugfs, fe,
			    &rtl_fe_mcast_l3_fops);
}

struct rtl_fe_mcast_l3 *rtl_fe_mcast_l3_start(struct rtl_fe *fe)
{
	struct rtl_fe_mcast_l3 *l3;
	int ret;

	l3 = kzalloc(sizeof(*l3), GFP_KERNEL);
	if (!l3)
		return ERR_PTR(-ENOMEM);

	l3->fe = fe;
	INIT_DELAYED_WORK(&l3->work, rtl_fe_mcast_l3_work);
	spin_lock_init(&l3->ev_lock);
	INIT_LIST_HEAD(&l3->events);
	spin_lock_init(&l3->pkt_lock);
	INIT_LIST_HEAD(&l3->vifs);
	INIT_LIST_HEAD(&l3->routes);

	l3->hooks[0] = (struct nf_hook_ops){
		.hook = rtl_fe_mcast_l3_hook_v4,
		.priv = l3,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_FORWARD,
		.priority = INT_MAX,
	};
	l3->hooks[1] = (struct nf_hook_ops){
		.hook = rtl_fe_mcast_l3_hook_v6,
		.priv = l3,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_FORWARD,
		.priority = INT_MAX,
	};
	ret = nf_register_net_hooks(&init_net, l3->hooks,
				    ARRAY_SIZE(l3->hooks));
	if (ret)
		goto err_free;

	l3->netdev_nb.notifier_call = rtl_fe_mcast_l3_netdev_event;
	ret = register_netdevice_notifier(&l3->netdev_nb);
	if (ret)
		goto err_nf;

	l3->fib_nb.notifier_call = rtl_fe_mcast_l3_fib_event;
	ret = register_fib_notifier(&init_net, &l3->fib_nb,
				    rtl_fe_mcast_l3_fib_aborted, NULL);
	if (ret)
		goto err_netdev;

	return l3;

err_netdev:
	unregister_netdevice_notifier(&l3->netdev_nb);
err_nf:
	nf_unregister_net_hooks(&init_net, l3->hooks, ARRAY_SIZE(l3->hooks));
err_free:
	kfree(l3);
	return ERR_PTR(ret);
}

void rtl_fe_mcast_l3_stop(struct rtl_fe_mcast_l3 *l3)
{
	struct rtl_fe *fe;
	struct rtl_fe_flow *flow, *fnext;
	struct rtl_fe_mcast_l3_ev *ev, *enext;
	struct rtl_fe_mcast_l3_route *r, *rnext;
	struct rtl_fe_mcast_l3_vif *vif, *vnext;

	if (!l3)
		return;
	fe = l3->fe;

	WRITE_ONCE(l3->stopping, true);
	nf_unregister_net_hooks(&init_net, l3->hooks, ARRAY_SIZE(l3->hooks));
	unregister_netdevice_notifier(&l3->netdev_nb);
	unregister_fib_notifier(&init_net, &l3->fib_nb);
	cancel_delayed_work_sync(&l3->work);

	rtnl_lock();
	mutex_lock(&fe->lock);
	list_for_each_entry_safe(flow, fnext, &fe->mcast_l3_flows,
				 mcast_l3_list) {
		struct rtl_fe_mcast_l3_meta *meta = flow->mcast_l3_meta;

		if (meta)
			meta->route = NULL;
		rtl_fe_delete(fe, flow);
	}
	list_for_each_entry_safe(ev, enext, &l3->events, list) {
		list_del(&ev->list);
		if (ev->mfc)
			mr_cache_put(ev->mfc);
		kfree(ev);
	}
	list_for_each_entry_safe(r, rnext, &l3->routes, list) {
		list_del(&r->list);
		r->mfc->mfc_flags &= ~MFC_OFFLOAD;
		mr_cache_put(r->mfc);
		kfree(r);
	}
	list_for_each_entry_safe(vif, vnext, &l3->vifs, list) {
		list_del(&vif->list);
		kfree(vif);
	}
	fe->mcast_l3 = NULL;
	mutex_unlock(&fe->lock);
	rtnl_unlock();

	kfree(l3);
}
