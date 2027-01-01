// SPDX-License-Identifier: GPL-2.0-or-later
#include <linux/etherdevice.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <linux/in.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/module.h>
#include <net/ipv6.h>
#include <linux/netfilter.h>
#include <linux/netfilter_bridge.h>
#include <linux/ppp_defs.h>
#include <linux/soc/realtek/rtl9617c-bridge.h>
#include <linux/rtnetlink.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/unaligned.h>
#include <net/net_namespace.h>
#include <net/pkt_cls.h>
#include <net/switchdev.h>

#include "fe_priv.h"
#include "fe_mcast.h"
#include "fe_mcast_l3.h"
#include "rtl9617c_itu.h"

#define FE_BRIDGE_PENDING	256
#define FE_PPPOE_VER_TYPE	0x11

static unsigned int learned_max = 16384;
module_param(learned_max, uint, 0644);
MODULE_PARM_DESC(learned_max, "Maximum number of learned bridge flows");

struct rtl_fe_bridge_packet {
	struct net *net;
	struct rtl9617c_bridge_frame input;
	struct rtl9617c_bridge_frame output;
	unsigned int bridge;
	unsigned int ingress;
	unsigned int egress;
	u16 vid;
};

struct rtl_fe_bridge_hook {
	struct list_head list;
	struct nf_hook_ops ops;
};

struct rtl_fe_bridge_flush {
	struct list_head list;
	unsigned int ifindex;
	unsigned int bridge_ifindex;
	u8 addr[ETH_ALEN];
	u16 vid;
	bool has_addr;
};

struct rtl_fe_bridge_snap {
	unsigned long cookie;
	u64 gen;
	struct net *net;
	unsigned int bridge_index;
	unsigned int bridge_ingress;
	unsigned int bridge_egress;
	u8 source[ETH_ALEN];
	u8 destination[ETH_ALEN];
	unsigned long lastused;
	u16 vid;
	u16 mcast_hw_index;
	bool mcast;
	bool refreshed;
	bool expire;
};

struct rtl_fe_bridge {
	struct rtl_fe *fe;
	struct delayed_work work;
	struct notifier_block netdev_nb;
	struct notifier_block switchdev_nb;
	struct notifier_block switchdev_blocking_nb;
	struct nf_hook_ops hooks[2];
	struct list_head ingress_hooks;
	struct list_head flush_list;
	spinlock_t pending_lock;
	unsigned int read;
	unsigned int write;
	atomic_t epoch;
	atomic_t flush;
	unsigned int learned;
	u64 drops;
	bool stopping;
	struct rtl_fe_bridge_packet pending[FE_BRIDGE_PENDING];
};

static struct net_device *rtl_fe_bridge_lower(struct net_device *dev,
					      struct rtl9617c_bridge_frame *frame,
					      u32 priority)
{
	while (is_vlan_dev(dev)) {
		if (frame->tags == 2)
			return NULL;
		frame->tag[1] = frame->tag[0];
		frame->tag[0] = (struct rtl9617c_bridge_tag){
			.tci = vlan_dev_vlan_id(dev) |
			       vlan_dev_get_egress_qos_mask(dev, priority),
			.protocol = ntohs(vlan_dev_vlan_proto(dev)),
		};
		frame->tags++;
		dev = vlan_dev_real_dev(dev);
	}
	return dev;
}

static bool rtl_fe_bridge_host_joined(struct net_device *brdev, const u8 *mac)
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

static bool rtl_fe_bridge_mcast_egress_uniform(struct net_device *brdev,
					       struct net_device *in_port,
					       struct net_device *out_port)
{
	bool out_vlan = is_vlan_dev(out_port);
	__be16 out_proto = out_vlan ? vlan_dev_vlan_proto(out_port) : 0;
	u16 out_vid = out_vlan ? vlan_dev_vlan_id(out_port) : 0;
	struct net_device *lower;
	struct list_head *iter;

	if (!brdev || br_vlan_enabled(brdev))
		return false;
	if (out_vlan && is_vlan_dev(vlan_dev_real_dev(out_port)))
		return false;

	netdev_for_each_lower_dev(brdev, lower, iter) {
		if (lower == in_port || lower == out_port)
			continue;
		if (is_vlan_dev(lower) != out_vlan)
			return false;
		if (out_vlan &&
		    (is_vlan_dev(vlan_dev_real_dev(lower)) ||
		     vlan_dev_vlan_proto(lower) != out_proto ||
		     vlan_dev_vlan_id(lower) != out_vid))
			return false;
	}
	return true;
}

static int rtl_fe_bridge_frame(struct sk_buff *skb,
			       struct rtl9617c_bridge_frame *frame)
{
	__be16 protocol = eth_hdr(skb)->h_proto;
	struct vlan_hdr storage, *vlan;
	unsigned int offset = 0;

	ether_addr_copy(frame->source, eth_hdr(skb)->h_source);
	ether_addr_copy(frame->destination, eth_hdr(skb)->h_dest);
	if (!is_valid_ether_addr(frame->source) ||
	    (!is_valid_ether_addr(frame->destination) &&
	     !(rtl_fe_mcast_hw_enabled() &&
	       rtl_fe_mcast_is_data_mac(frame->destination))))
		return -EINVAL;

	if (skb_vlan_tag_present(skb)) {
		frame->tag[0] = (struct rtl9617c_bridge_tag){
			.tci = skb_vlan_tag_get(skb),
			.protocol = ntohs(skb->vlan_proto),
		};
		frame->tags = 1;
	}
	while (eth_type_vlan(protocol)) {
		if (frame->tags == 2)
			return -E2BIG;
		vlan = skb_header_pointer(skb, offset, sizeof(storage), &storage);
		if (!vlan)
			return -EINVAL;
		frame->tag[frame->tags++] = (struct rtl9617c_bridge_tag){
			.tci = ntohs(vlan->h_vlan_TCI),
			.protocol = ntohs(protocol),
		};
		protocol = vlan->h_vlan_encapsulated_proto;
		offset += sizeof(storage);
	}

	frame->protocol = ntohs(protocol);
	if (is_multicast_ether_addr(frame->destination)) {
		if (protocol == htons(ETH_P_IP)) {
			struct iphdr iphdr_buf;
			const struct iphdr *iph;

			iph = skb_header_pointer(skb, offset,
						 sizeof(iphdr_buf),
						 &iphdr_buf);
			if (!iph || iph->protocol == IPPROTO_IGMP ||
			    ipv4_is_local_multicast(iph->daddr))
				return -EINVAL;
		} else if (protocol == htons(ETH_P_IPV6)) {
			struct ipv6hdr ip6hdr_buf;
			const struct ipv6hdr *ip6h;

			ip6h = skb_header_pointer(skb, offset,
						  sizeof(ip6hdr_buf),
						  &ip6hdr_buf);
			if (!ip6h || ip6h->nexthdr == IPPROTO_HOPOPTS ||
			    ipv6_addr_scope(&ip6h->daddr) <=
			    IPV6_ADDR_SCOPE_LINKLOCAL)
				return -EINVAL;
		}
	}
	if (protocol == htons(ETH_P_PPP_SES)) {
		u8 hdr[8];
		const u8 *pppoe;
		u16 ppp;

		pppoe = skb_header_pointer(skb, offset, sizeof(hdr), hdr);
		if (!pppoe || pppoe[0] != FE_PPPOE_VER_TYPE || pppoe[1])
			return -EINVAL;
		ppp = get_unaligned_be16(pppoe + 6);
		if (ppp != PPP_IP && ppp != PPP_IPV6)
			return -EOPNOTSUPP;
		frame->session = get_unaligned_be16(pppoe + 2);
		frame->ppp_protocol = ppp;
	}
	return 0;
}

static unsigned int rtl_fe_bridge_ingress(void *priv, struct sk_buff *skb,
					  const struct nf_hook_state *state)
{
	struct rtl9617c_bridge_frame frame = { }, *saved;
	const struct rtl9617c_bridge_frame *received;
	struct rtl_fe_bridge *bridge = priv;

	if (!rtl_fe_is_enabled(bridge->fe) || !rtl_fe_has_bindings(bridge->fe) ||
	    !tc_can_offload(state->in) || skb_is_gso(skb) ||
	    rtl_fe_bridge_frame(skb, &frame))
		return NF_ACCEPT;

	frame.ingress = state->in->ifindex;
	frame.epoch = atomic_read(&bridge->epoch);
	received = skb_ext_find(skb, SKB_EXT_RTL9617C_BRIDGE);
	if (received && received->pon_gem) {
		frame.pon_gem = received->pon_gem;
		frame.pon_generation = received->pon_generation;
		frame.tags = received->tags;
		memcpy(frame.tag, received->tag, sizeof(frame.tag));
	}
	saved = skb_ext_add(skb, SKB_EXT_RTL9617C_BRIDGE);
	if (saved)
		*saved = frame;
	return NF_ACCEPT;
}

static bool rtl_fe_bridge_net_hooked(struct rtl_fe_bridge *bridge, struct net *net)
{
	struct rtl_fe_bridge_hook *hook;

	list_for_each_entry(hook, &bridge->ingress_hooks, list)
		if (dev_net(hook->ops.dev) == net)
			return true;
	return false;
}

static void rtl_fe_bridge_unhook(struct rtl_fe_bridge *bridge,
				 struct rtl_fe_bridge_hook *hook)
{
	struct net *net = dev_net(hook->ops.dev);

	nf_unregister_net_hook(net, &hook->ops);
	list_del(&hook->list);
	kfree(hook);
	if (!rtl_fe_bridge_net_hooked(bridge, net))
		nf_unregister_net_hooks(net, bridge->hooks, ARRAY_SIZE(bridge->hooks));
}

static void rtl_fe_bridge_hook_dev(struct rtl_fe_bridge *bridge,
				   struct net_device *dev, bool add)
{
	struct rtl_fe_bridge_hook *hook;
	bool first, known;
	int ret;

	list_for_each_entry(hook, &bridge->ingress_hooks, list) {
		if (hook->ops.dev != dev)
			continue;
		if (!add)
			rtl_fe_bridge_unhook(bridge, hook);
		return;
	}
	if (!add)
		return;

	mutex_lock(&bridge->fe->lock);
	known = rtl_fe_port_find(bridge->fe, dev);
	mutex_unlock(&bridge->fe->lock);
	if (!known)
		return;

	hook = kzalloc(sizeof(*hook), GFP_KERNEL);
	if (!hook)
		return;
	hook->ops = (struct nf_hook_ops){
		.hook = rtl_fe_bridge_ingress,
		.priv = bridge,
		.dev = dev,
		.pf = NFPROTO_NETDEV,
		.hooknum = NF_NETDEV_INGRESS,
		.priority = INT_MIN + 1,
	};
	ret = nf_register_net_hook(dev_net(dev), &hook->ops);
	if (ret) {
		kfree(hook);
		return;
	}

	first = !rtl_fe_bridge_net_hooked(bridge, dev_net(dev));
	if (first) {
		ret = nf_register_net_hooks(dev_net(dev), bridge->hooks,
					    ARRAY_SIZE(bridge->hooks));
		if (ret) {
			nf_unregister_net_hook(dev_net(dev), &hook->ops);
			kfree(hook);
			return;
		}
	}
	list_add_tail(&hook->list, &bridge->ingress_hooks);
}

static unsigned int rtl_fe_bridge_capture(void *priv, struct sk_buff *skb,
					  const struct nf_hook_state *state)
{
	struct rtl9617c_bridge_frame frame = { }, *saved;
	struct rtl9617c_bridge_frame unwrapped = { };
	const struct rtl9617c_bridge_frame *wire;
	struct rtl_fe_bridge *bridge = priv;
	struct net_device *brdev, *lower;
	u16 protocol;

	if (!rtl_fe_is_enabled(bridge->fe) || !rtl_fe_has_bindings(bridge->fe) ||
	    skb_is_gso(skb) || !state->in ||
	    rtl_fe_bridge_frame(skb, &frame))
		return NF_ACCEPT;

	frame.port = state->in->ifindex;
	brdev = netdev_master_upper_dev_get_rcu(state->in);
	if (!brdev || !netif_is_bridge_master(brdev))
		return NF_ACCEPT;
	if (br_vlan_enabled(brdev)) {
		br_vlan_get_proto(brdev, &protocol);
		if (frame.tags && frame.tag[0].protocol == protocol)
			frame.vid = frame.tag[0].tci & VLAN_VID_MASK;
		if (!frame.vid && br_vlan_get_pvid_rcu(state->in, &frame.vid))
			return NF_ACCEPT;
	}

	wire = skb_ext_find(skb, SKB_EXT_RTL9617C_BRIDGE);
	if (!wire || wire->epoch != (u32)atomic_read(&bridge->epoch) ||
	    wire->port)
		return NF_ACCEPT;
	lower = rtl_fe_bridge_lower(state->in, &unwrapped, skb->priority);
	if (!lower || lower->ifindex != wire->ingress)
		return NF_ACCEPT;
	frame.ingress = wire->ingress;
	frame.epoch = wire->epoch;
	frame.pon_gem = wire->pon_gem;
	frame.pon_generation = wire->pon_generation;
	frame.tags = wire->tags;
	memcpy(frame.tag, wire->tag, sizeof(frame.tag));
	saved = skb_ext_add(skb, SKB_EXT_RTL9617C_BRIDGE);
	if (saved)
		*saved = frame;
	return NF_ACCEPT;
}

static unsigned int rtl_fe_bridge_forward(void *priv, struct sk_buff *skb,
					  const struct nf_hook_state *state)
{
	const struct rtl9617c_bridge_frame *saved;
	struct rtl_fe_bridge_packet packet = { .net = state->net };
	struct rtl_fe_bridge *bridge = priv;
	struct net_device *brdev, *lower;
	unsigned int next;

	saved = skb_ext_find(skb, SKB_EXT_RTL9617C_BRIDGE);
	if (!saved || !saved->port || !state->out ||
	    saved->epoch != (u32)atomic_read(&bridge->epoch) ||
	    rtl_fe_bridge_frame(skb, &packet.output))
		return NF_ACCEPT;

	lower = rtl_fe_bridge_lower(state->out, &packet.output, skb->priority);
	brdev = netdev_master_upper_dev_get_rcu(state->out);
	if (!lower || !brdev || !netif_is_bridge_master(brdev))
		return NF_ACCEPT;

	packet.input = *saved;
	packet.output.port = state->out->ifindex;
	packet.egress = lower->ifindex;
	packet.ingress = saved->port;
	packet.bridge = brdev->ifindex;
	packet.vid = saved->vid;
	if (packet.input.protocol != packet.output.protocol ||
	    packet.input.session != packet.output.session ||
	    packet.input.ppp_protocol != packet.output.ppp_protocol ||
	    !ether_addr_equal(packet.input.source, packet.output.source) ||
	    !ether_addr_equal(packet.input.destination, packet.output.destination))
		return NF_ACCEPT;

	spin_lock_bh(&bridge->pending_lock);
	next = (bridge->write + 1) % FE_BRIDGE_PENDING;
	if (next != bridge->read && maybe_get_net(packet.net)) {
		bridge->pending[bridge->write] = packet;
		bridge->write = next;
	}
	spin_unlock_bh(&bridge->pending_lock);
	mod_delayed_work(system_wq, &bridge->work, 0);
	return NF_ACCEPT;
}

static bool rtl_fe_bridge_ports(struct net *net, unsigned int index,
				unsigned int ingress, unsigned int egress,
				const u8 *source, const u8 *destination,
				u16 vid, bool mcast)
{
	struct net_device *brdev, *in, *out;
	bool ok = false;

	rcu_read_lock();
	brdev = dev_get_by_index_rcu(net, index);
	in = dev_get_by_index_rcu(net, ingress);
	out = dev_get_by_index_rcu(net, egress);
	if (!brdev || !in || !out || !netif_running(in) || !netif_running(out) ||
	    !netif_carrier_ok(in) || !netif_carrier_ok(out) ||
	    netdev_master_upper_dev_get_rcu(in) != brdev ||
	    netdev_master_upper_dev_get_rcu(out) != brdev ||
	    br_port_get_stp_state(in) != BR_STATE_FORWARDING ||
	    br_port_get_stp_state(out) != BR_STATE_FORWARDING)
		goto out_unlock;
	if (br_fdb_find_port(brdev, source, vid) != in)
		goto out_unlock;
	ok = mcast || br_fdb_find_port(brdev, destination, vid) == out;
out_unlock:
	rcu_read_unlock();
	return ok;
}

static bool rtl_fe_bridge_known(struct rtl_fe *fe, const struct rtl_fe_rule *data,
				const struct rtl_fe_bridge_packet *packet)
{
	struct rtl_fe_flow *flow;

	list_for_each_entry(flow, &fe->bridge_flows, bridge_list) {
		if (flow->input == data->input &&
		    flow->mcast == data->action.mcast &&
		    (flow->mcast || flow->output == data->output) &&
		    flow->ethernet_protocol == packet->input.protocol &&
		    flow->ingress_session == packet->input.session &&
		    flow->bridge_ppp_protocol == packet->input.ppp_protocol &&
		    flow->bridge_vid == packet->vid &&
		    ether_addr_equal(flow->ethernet_source, packet->input.source) &&
		    ether_addr_equal(flow->destination, packet->input.destination) &&
		    flow->bridge_tags == packet->input.tags &&
		    !memcmp(flow->bridge_tag, packet->input.tag,
			    sizeof(packet->input.tag)))
			return true;
	}
	return false;
}

static int rtl_fe_bridge_learn(struct rtl_fe_bridge *bridge,
			       const struct rtl_fe_bridge_packet *packet)
{
	const struct rtl9617c_bridge_frame *in = &packet->input;
	const struct rtl9617c_bridge_frame *out = &packet->output;
	struct rtl_fe_rule data = {
		.kind = RTL_FE_RULE_BRIDGE,
		.vlan_exact = true,
	};
	struct rtl_fe *fe = bridge->fe;
	struct rtl_fe_flow *flow;
	struct rtl9617c_bridge_frame unwrapped = { };
	struct net_device *in_dev, *lower;
	bool mcast = is_multicast_ether_addr(in->destination);
	u16 mcast_hw_index = RTL_FE_MCAST_NONE;
	u8 mcast_ports = 0;
	unsigned int i;
	int ret;

	if (in->epoch != (u32)atomic_read(&bridge->epoch))
		return -ENOENT;
	in_dev = __dev_get_by_index(packet->net, packet->ingress);
	lower = in_dev ? rtl_fe_bridge_lower(in_dev, &unwrapped, 0) : NULL;
	if (!lower || lower->ifindex != in->ingress ||
	    !rtl_fe_bridge_ports(packet->net, packet->bridge, packet->ingress,
				 out->port, in->source, in->destination,
				 packet->vid, mcast))
		return -ENOENT;

	data.input = rtl_fe_port_find(fe, __dev_get_by_index(packet->net, in->ingress));
	data.output = rtl_fe_port_find(fe, __dev_get_by_index(packet->net,
							      packet->egress));
	if (!data.input || !data.output || data.input == data.output || in->tags > 2)
		return -EOPNOTSUPP;
	if (mcast) {
		struct net_device *brdev = __dev_get_by_index(packet->net,
							      packet->bridge);
		struct net_device *in_port = __dev_get_by_index(packet->net,
								packet->ingress);
		struct net_device *out_port = __dev_get_by_index(packet->net,
								 out->port);

		if (rtl_fe_bridge_host_joined(brdev, in->destination))
			return -EOPNOTSUPP;
		if (!rtl_fe_mcast_lookup_hw(fe, packet->net, packet->bridge,
					    in->destination, packet->vid,
					    &mcast_hw_index, &mcast_ports))
			return -ENOENT;
		if (fe->itu_netdev && data.output->netdev == fe->itu_netdev)
			return -EOPNOTSUPP;
		if ((in->tags != out->tags ||
		     memcmp(in->tag, out->tag, sizeof(in->tag))) &&
		    !rtl_fe_bridge_mcast_egress_uniform(brdev, in_port,
							out_port))
			return -EOPNOTSUPP;
		data.action.mcast = true;
	}
	if (rtl_fe_bridge_known(fe, &data, packet))
		return 0;

	data.key = (struct rtl_fe_key){
		.ingress = data.input->source,
		.llid = data.input->llid,
		.mask = RTL_FE_MASK_LEARN,
	};
	data.action = (struct rtl_fe_action){
		.bridge = 1,
		.mcast = mcast,
		.destination = mcast ? mcast_hw_index : data.output->destination,
		.deep_queue = mcast ? 0 : rtl_fe_use_deep_queue(fe, data.input,
								data.output),
	};
	data.ethernet_protocol = in->protocol;
	data.pppoe_input = in->protocol == ETH_P_PPP_SES;
	data.pppoe_session = in->session;
	if (data.pppoe_input) {
		data.key.mask = RTL_FE_MASK_LEARN_PPPOE;
		data.ppp_protocol_slot = fe->ppp_protocol_ids[in->ppp_protocol == PPP_IPV6];
	}
	if (data.input->wifi_id)
		data.key.mask = data.pppoe_input ? RTL_FE_MASK_WIFI_LEARN_PPPOE :
						   RTL_FE_MASK_WIFI_LEARN;
	data.action.check_mask = data.key.mask;
	ether_addr_copy(data.source, in->source);
	ether_addr_copy(data.destination, in->destination);

	data.vlan_count = in->tags;
	for (i = 0; i < in->tags; i++) {
		ret = rtl_fe_vlan_tpid(htons(in->tag[i].protocol));
		if (ret < 0)
			return ret;
		data.vlan[i] = (struct rtl_fe_vlan){
			.vid = in->tag[i].tci & VLAN_VID_MASK,
			.tpid = ret,
		};
		data.ingress_tci[i] = in->tag[i].tci;
	}

	data.action.vlan_count = out->tags;
	data.action.vlan_set = in->tags != out->tags ||
			       memcmp(in->tag, out->tag, sizeof(in->tag));
	for (i = 0; i < out->tags; i++) {
		ret = rtl_fe_vlan_tpid(htons(out->tag[i].protocol));
		if (ret < 0)
			return ret;
		data.action.vlan[i] = (struct rtl_fe_vlan){
			.vid = out->tag[i].tci & VLAN_VID_MASK,
			.tpid = ret,
			.priority = out->tag[i].tci >> VLAN_PRIO_SHIFT,
			.dei = !!(out->tag[i].tci & VLAN_CFI_MASK),
		};
	}

	ret = rtl_fe_itu_learn(&data, in->pon_gem, in->pon_generation);
	if (ret)
		return ret;

	data.ethernet_bytes = ETH_HLEN + VLAN_HLEN * data.action.vlan_count +
			      (data.pppoe_input ? 8 : 0);
	if (bridge->learned >= learned_max) {
		bridge->drops++;
		return -ENOSPC;
	}

	ret = rtl_fe_install(data.input, &data, 0, &flow);
	if (ret)
		return ret;

	bridge->learned++;
	flow->learned = true;
	flow->mcast = mcast;
	flow->mcast_hw_index = mcast ? mcast_hw_index : RTL_FE_MCAST_NONE;
	flow->bridge_index = packet->bridge;
	flow->bridge_vid = packet->vid;
	flow->bridge_ingress = packet->ingress;
	flow->bridge_egress = out->port;
	flow->bridge_tags = in->tags;
	flow->bridge_ppp_protocol = in->ppp_protocol;
	memcpy(flow->bridge_tag, in->tag, sizeof(flow->bridge_tag));
	list_add_tail(&flow->bridge_list, &fe->bridge_flows);
	return 0;
}

static bool rtl_fe_bridge_age_hw(struct rtl_fe *fe, struct rtl_fe_flow *flow)
{
	unsigned int age;

	if (rtl_fe_age_read(fe, flow->hash_index, &age))
		return false;
	if (age > 1) {
		rtl_fe_age_write(fe, flow->hash_index, 1);
		flow->lastused = jiffies;
		return true;
	}
	return false;
}

static bool rtl_fe_bridge_snap_valid(struct rtl_fe *fe,
				     struct rtl_fe_bridge_snap *snap)
{
	struct net_device *brdev;
	unsigned long lifetime;
	u16 cur_hw = RTL_FE_MCAST_NONE;
	u8 mcast_ports = 0;

	brdev = __dev_get_by_index(snap->net, snap->bridge_index);
	if (!brdev ||
	    !rtl_fe_bridge_ports(snap->net, snap->bridge_index,
				 snap->bridge_ingress, snap->bridge_egress,
				 snap->source, snap->destination,
				 snap->vid, snap->mcast) ||
	    (snap->mcast && (rtl_fe_bridge_host_joined(brdev, snap->destination) ||
			     !rtl_fe_mcast_lookup_hw(fe, snap->net,
						     snap->bridge_index,
						     snap->destination, snap->vid,
						     &cur_hw,
						     &mcast_ports) ||
			     cur_hw != snap->mcast_hw_index)))
		return false;

	if (snap->refreshed) {
		struct net_device *in_dev;

		in_dev = __dev_get_by_index(snap->net, snap->bridge_ingress);
		if (in_dev)
			br_fdb_refresh_offload(in_dev, snap->source,
					       snap->vid, true);
		if (!snap->mcast) {
			struct net_device *out_dev;

			out_dev = __dev_get_by_index(snap->net,
						     snap->bridge_egress);
			if (out_dev)
				br_fdb_refresh_offload(out_dev,
						       snap->destination,
						       snap->vid, false);
		}
		return true;
	}

	lifetime = clock_t_to_jiffies(br_get_ageing_time(brdev));
	return !lifetime || !time_after(jiffies, snap->lastused + lifetime);
}

static bool rtl_fe_bridge_flush_match(const struct rtl_fe_bridge_flush *entry,
				      const struct rtl_fe_flow *flow)
{
	if (entry->has_addr) {
		if (entry->bridge_ifindex &&
		    flow->bridge_index != entry->bridge_ifindex)
			return false;
		if (flow->bridge_vid != entry->vid)
			return false;
		return ether_addr_equal(flow->ethernet_source, entry->addr) ||
		       ether_addr_equal(flow->destination, entry->addr);
	}
	return flow->bridge_index == entry->ifindex ||
	       flow->bridge_ingress == entry->ifindex ||
	       flow->bridge_egress == entry->ifindex;
}

static void rtl_fe_bridge_free_flushes(struct list_head *flushes)
{
	struct rtl_fe_bridge_flush *entry, *next;

	list_for_each_entry_safe(entry, next, flushes, list) {
		list_del(&entry->list);
		kfree(entry);
	}
}

static void rtl_fe_bridge_work(struct work_struct *work)
{
	struct rtl_fe_bridge *bridge = container_of(to_delayed_work(work),
						    struct rtl_fe_bridge, work);
	bool flush_all = atomic_xchg(&bridge->flush, 0);
	struct rtl_fe_bridge_snap *snaps = NULL;
	unsigned int snap_cap = 0, snap_cnt = 0, i;
	struct rtl_fe *fe = bridge->fe;
	unsigned int budget = FE_BRIDGE_PENDING;
	struct rtl_fe_flow *flow, *next;
	struct rtl_fe_bridge_flush *entry;
	LIST_HEAD(flushes);
	bool has_expire = false;
	bool active = false;

	spin_lock_bh(&bridge->pending_lock);
	list_splice_init(&bridge->flush_list, &flushes);
	spin_unlock_bh(&bridge->pending_lock);

	mutex_lock(&fe->lock);
	list_for_each_entry_safe(flow, next, &fe->bridge_flows, bridge_list) {
		bool hit = false;

		if (flow->deleting || flow->input->retired || flow->output->retired) {
			rtl_fe_delete(fe, flow);
			continue;
		}
		if (flush_all) {
			rtl_fe_delete(fe, flow);
			continue;
		}
		list_for_each_entry(entry, &flushes, list) {
			if (rtl_fe_bridge_flush_match(entry, flow)) {
				rtl_fe_delete(fe, flow);
				hit = true;
				break;
			}
		}
		if (hit)
			continue;
		snap_cap++;
	}
	if (snap_cap)
		snaps = kvcalloc(snap_cap, sizeof(*snaps), GFP_KERNEL);
	if (snaps) {
		list_for_each_entry(flow, &fe->bridge_flows, bridge_list) {
			struct rtl_fe_bridge_snap *s;

			if (snap_cnt >= snap_cap)
				break;
			s = &snaps[snap_cnt++];
			s->cookie = flow->cookie;
			s->gen = flow->gen;
			s->net = get_net(dev_net(flow->input->netdev));
			s->bridge_index = flow->bridge_index;
			s->bridge_ingress = flow->bridge_ingress;
			s->bridge_egress = flow->bridge_egress;
			ether_addr_copy(s->source, flow->ethernet_source);
			ether_addr_copy(s->destination, flow->destination);
			s->vid = flow->bridge_vid;
			s->mcast = flow->mcast;
			s->mcast_hw_index = flow->mcast_hw_index;
			s->refreshed = rtl_fe_bridge_age_hw(fe, flow);
			s->lastused = flow->lastused;
		}
	}
	mutex_unlock(&fe->lock);

	rtl_fe_bridge_free_flushes(&flushes);

	rtnl_lock();
	for (i = 0; i < snap_cnt; i++) {
		if (!rtl_fe_bridge_snap_valid(fe, &snaps[i])) {
			snaps[i].expire = true;
			has_expire = true;
		}
	}

	mutex_lock(&fe->lock);
	if (has_expire) {
		for (i = 0; i < snap_cnt; i++) {
			if (!snaps[i].expire)
				continue;
			list_for_each_entry_safe(flow, next, &fe->bridge_flows,
						 bridge_list) {
				if (flow->cookie == snaps[i].cookie &&
				    flow->gen == snaps[i].gen) {
					rtl_fe_delete(fe, flow);
					break;
				}
			}
		}
	}
	while (budget--) {
		struct rtl_fe_bridge_packet packet;

		spin_lock_bh(&bridge->pending_lock);
		if (bridge->read == bridge->write) {
			spin_unlock_bh(&bridge->pending_lock);
			break;
		}
		packet = bridge->pending[bridge->read];
		bridge->read = (bridge->read + 1) % FE_BRIDGE_PENDING;
		spin_unlock_bh(&bridge->pending_lock);

		rtl_fe_bridge_learn(bridge, &packet);
		put_net(packet.net);
	}

	list_for_each_entry(flow, &fe->bridge_flows, bridge_list) {
		if (flow->published) {
			active = true;
			break;
		}
	}
	mutex_unlock(&fe->lock);
	rtnl_unlock();

	for (i = 0; i < snap_cnt; i++)
		put_net(snaps[i].net);
	kvfree(snaps);

	if (active && !READ_ONCE(bridge->stopping))
		queue_delayed_work(system_wq, &bridge->work, HZ);
}

static void rtl_fe_bridge_invalidate(struct rtl_fe_bridge *bridge, bool flush)
{
	atomic_inc(&bridge->epoch);
	if (flush)
		atomic_set(&bridge->flush, 1);
	mod_delayed_work(system_wq, &bridge->work, 0);
}

static void rtl_fe_bridge_queue_flush(struct rtl_fe_bridge *bridge,
				      struct net_device *dev,
				      const u8 *addr, u16 vid)
{
	struct rtl_fe_bridge_flush *entry;
	struct net_device *upper;

	if (!dev) {
		rtl_fe_bridge_invalidate(bridge, true);
		return;
	}

	entry = kmalloc(sizeof(*entry), GFP_ATOMIC);
	if (!entry) {
		rtl_fe_bridge_invalidate(bridge, true);
		return;
	}
	entry->ifindex = dev->ifindex;
	entry->bridge_ifindex = 0;
	if (netif_is_bridge_master(dev)) {
		entry->bridge_ifindex = dev->ifindex;
	} else {
		rcu_read_lock();
		upper = netdev_master_upper_dev_get_rcu(dev);
		if (upper && netif_is_bridge_master(upper))
			entry->bridge_ifindex = upper->ifindex;
		rcu_read_unlock();
	}
	entry->vid = vid;
	entry->has_addr = addr != NULL;
	if (addr)
		ether_addr_copy(entry->addr, addr);

	spin_lock_bh(&bridge->pending_lock);
	list_add_tail(&entry->list, &bridge->flush_list);
	spin_unlock_bh(&bridge->pending_lock);
	atomic_inc(&bridge->epoch);
	mod_delayed_work(system_wq, &bridge->work, 0);
}

static int rtl_fe_bridge_netdev_event(struct notifier_block *nb,
				      unsigned long event, void *ptr)
{
	struct rtl_fe_bridge *bridge = container_of(nb, struct rtl_fe_bridge,
						    netdev_nb);
	struct net_device *dev = netdev_notifier_info_to_dev(ptr);

	switch (event) {
	case NETDEV_REGISTER:
	case NETDEV_UP:
		rtl_fe_bridge_hook_dev(bridge, dev, true);
		break;
	case NETDEV_UNREGISTER:
		rtl_fe_mcast_port_gone(bridge->fe, dev);
		rtl_fe_bridge_hook_dev(bridge, dev, false);
		rtl_fe_bridge_queue_flush(bridge, dev, NULL, 0);
		break;
	case NETDEV_CHANGEUPPER: {
		struct netdev_notifier_changeupper_info *cu = ptr;

		if (!cu->linking && netif_is_bridge_master(cu->upper_dev))
			rtl_fe_mcast_port_unlink(bridge->fe, dev);
		fallthrough;
	}
	case NETDEV_DOWN:
	case NETDEV_CHANGE:
	case NETDEV_PRECHANGEUPPER:
	case NETDEV_CHANGEINFODATA:
	case NETDEV_CHANGEADDR:
		rtl_fe_bridge_queue_flush(bridge, dev, NULL, 0);
		break;
	}
	return NOTIFY_DONE;
}

static int rtl_fe_bridge_switchdev(struct rtl_fe_bridge *bridge,
				   unsigned long event, void *ptr,
				   bool blocking)
{
	switch (event) {
	case SWITCHDEV_FDB_ADD_TO_DEVICE:
	case SWITCHDEV_FDB_DEL_TO_DEVICE: {
		struct switchdev_notifier_fdb_info *fdb = ptr;

		rtl_fe_bridge_queue_flush(bridge,
					  switchdev_notifier_info_to_dev(&fdb->info),
					  fdb->addr, fdb->vid);
		rtl_fe_invalidate_wifi_mac(bridge->fe, fdb->addr);
		break;
	}
	case SWITCHDEV_PORT_OBJ_ADD:
	case SWITCHDEV_PORT_OBJ_DEL: {
		struct switchdev_notifier_port_obj_info *info = ptr;

		/* The bridge enqueues MDB objects with SWITCHDEV_F_DEFER, so
		 * the blocking chain runs them from switchdev's deferred
		 * workqueue (process context).  PORT_MDB updates MCE + ARB MC
		 * FIB when mcast_hw=1, and HOST_MDB prevents bypassing local
		 * bridge listeners; invalidating learned bridge flows ensures
		 * multicast hash actions track membership changes cleanly.
		 */
		if (blocking)
			rtl_fe_mcast_mdb_event(bridge->fe, event, ptr);
		rtl_fe_bridge_invalidate(bridge, true);
		rtl_fe_mcast_l3_invalidate(bridge->fe, false);
		if (info)
			rtl_fe_bridge_queue_flush(bridge,
						  switchdev_notifier_info_to_dev(&info->info),
						  NULL, 0);
		break;
	}
	case SWITCHDEV_PORT_ATTR_SET: {
		const struct switchdev_notifier_port_attr_info *info = ptr;

		/* Port multicast routing is not offloaded by this driver, so the
		 * attribute stays unhandled instead of being acknowledged. */
		if (info && info->attr &&
		    info->attr->id == SWITCHDEV_ATTR_ID_PORT_MROUTER)
			dev_dbg(bridge->fe->dev,
				"mcast: PORT_MROUTER attribute not offloaded\n");
		rtl_fe_bridge_invalidate(bridge, true);
		rtl_fe_mcast_l3_invalidate(bridge->fe, false);
		if (info)
			rtl_fe_bridge_queue_flush(bridge,
						  switchdev_notifier_info_to_dev(&info->info),
						  NULL, 0);
		break;
	}
	}
	return NOTIFY_DONE;
}

static int rtl_fe_bridge_switchdev_event(struct notifier_block *nb,
					 unsigned long event, void *ptr)
{
	return rtl_fe_bridge_switchdev(container_of(nb, struct rtl_fe_bridge,
						    switchdev_nb), event, ptr,
				       false);
}

static int rtl_fe_bridge_switchdev_blocking_event(struct notifier_block *nb,
						  unsigned long event, void *ptr)
{
	return rtl_fe_bridge_switchdev(container_of(nb, struct rtl_fe_bridge,
						    switchdev_blocking_nb), event,
				       ptr, true);
}

void rtl_fe_bridge_flow_removed(struct rtl_fe *fe)
{
	if (fe->bridge && fe->bridge->learned)
		fe->bridge->learned--;
}

static void rtl_fe_bridge_drain(struct rtl_fe_bridge *bridge)
{
	struct rtl_fe_bridge_flush *flush, *next;
	LIST_HEAD(flushes);

	spin_lock_bh(&bridge->pending_lock);
	list_splice_init(&bridge->flush_list, &flushes);
	spin_unlock_bh(&bridge->pending_lock);

	while (bridge->read != bridge->write) {
		put_net(bridge->pending[bridge->read].net);
		bridge->read = (bridge->read + 1) % FE_BRIDGE_PENDING;
	}

	list_for_each_entry_safe(flush, next, &flushes, list) {
		list_del(&flush->list);
		kfree(flush);
	}
}

struct rtl_fe_bridge *rtl_fe_bridge_start(struct rtl_fe *fe)
{
	struct rtl_fe_bridge *bridge;
	int ret;

	bridge = kvzalloc(sizeof(*bridge), GFP_KERNEL);
	if (!bridge)
		return ERR_PTR(-ENOMEM);

	bridge->fe = fe;
	INIT_LIST_HEAD(&bridge->ingress_hooks);
	INIT_LIST_HEAD(&bridge->flush_list);
	spin_lock_init(&bridge->pending_lock);
	INIT_DELAYED_WORK(&bridge->work, rtl_fe_bridge_work);
	bridge->netdev_nb.notifier_call = rtl_fe_bridge_netdev_event;
	bridge->switchdev_nb.notifier_call = rtl_fe_bridge_switchdev_event;
	bridge->switchdev_blocking_nb.notifier_call =
		rtl_fe_bridge_switchdev_blocking_event;
	bridge->hooks[0] = (struct nf_hook_ops){
		.hook = rtl_fe_bridge_capture,
		.priv = bridge,
		.pf = NFPROTO_BRIDGE,
		.hooknum = NF_BR_PRE_ROUTING,
		.priority = INT_MIN,
	};
	bridge->hooks[1] = (struct nf_hook_ops){
		.hook = rtl_fe_bridge_forward,
		.priv = bridge,
		.pf = NFPROTO_BRIDGE,
		.hooknum = NF_BR_POST_ROUTING,
		.priority = INT_MAX,
	};

	ret = register_switchdev_notifier(&bridge->switchdev_nb);
	if (ret)
		goto free;
	ret = register_switchdev_blocking_notifier(&bridge->switchdev_blocking_nb);
	if (ret)
		goto unregister_switchdev;
	ret = register_netdevice_notifier(&bridge->netdev_nb);
	if (ret)
		goto unregister_blocking;
	return bridge;

unregister_blocking:
	unregister_switchdev_blocking_notifier(&bridge->switchdev_blocking_nb);
unregister_switchdev:
	unregister_switchdev_notifier(&bridge->switchdev_nb);
free:
	WRITE_ONCE(bridge->stopping, true);
	cancel_delayed_work_sync(&bridge->work);
	rtl_fe_bridge_drain(bridge);
	kvfree(bridge);
	return ERR_PTR(ret);
}

void rtl_fe_bridge_stop(struct rtl_fe_bridge *bridge)
{
	struct rtl_fe_bridge_hook *hook, *next;

	WRITE_ONCE(bridge->stopping, true);
	unregister_netdevice_notifier(&bridge->netdev_nb);
	rtnl_lock();
	list_for_each_entry_safe(hook, next, &bridge->ingress_hooks, list)
		rtl_fe_bridge_unhook(bridge, hook);
	rtnl_unlock();
	unregister_switchdev_blocking_notifier(&bridge->switchdev_blocking_nb);
	unregister_switchdev_notifier(&bridge->switchdev_nb);
	cancel_delayed_work_sync(&bridge->work);
	rtl_fe_bridge_drain(bridge);
	mutex_lock(&bridge->fe->lock);
	bridge->fe->bridge = NULL;
	mutex_unlock(&bridge->fe->lock);
	kvfree(bridge);
}
