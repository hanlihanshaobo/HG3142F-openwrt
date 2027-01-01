// SPDX-License-Identifier: GPL-2.0-or-later
/* mac80211 Ethernet ingress and shared NI/FE Wi-Fi identity lifetime. */
#include <linux/etherdevice.h>
#include <linux/if_vlan.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/netfilter.h>
#include <linux/netfilter_netdev.h>
#include <linux/ppp_defs.h>
#include <linux/rtnetlink.h>
#include <linux/slab.h>
#include <linux/soc/realtek/rtl9617c-bridge.h>
#include <linux/unaligned.h>
#include <net/cfg80211.h>
#include <net/flow_offload.h>
#include <linux/rtl9617c-wifi.h>
#include "rtl9617c_ni.h"

struct rtl_wifi_port {
	struct list_head list;
	struct rtl9617c_ni_wifi_endpoint endpoint;
	struct nf_hook_ops hook;
	unsigned int id;
	bool hooked;
};

static LIST_HEAD(wifi_ports);
static atomic_long_t wifi_miss_drops;
static struct device *wifi_ni;
static bool wifi_registered;

static bool wifi_miss_test_and_clear(struct sk_buff *skb)
{
	struct rtl9617c_bridge_frame *frame;

	frame = skb_ext_find(skb, SKB_EXT_RTL9617C_BRIDGE);
	if (!frame || !frame->wifi_miss)
		return false;
	frame->wifi_miss = 0;
	return true;
}

static bool wifi_miss_set(struct sk_buff *skb)
{
	struct rtl9617c_bridge_frame *frame;
	bool existed = skb_ext_exist(skb, SKB_EXT_RTL9617C_BRIDGE);

	frame = skb_ext_add(skb, SKB_EXT_RTL9617C_BRIDGE);
	if (!frame)
		return false;
	if (!existed)
		memset(frame, 0, sizeof(*frame));
	frame->wifi_miss = 1;
	return true;
}

static unsigned int wifi_ingress(void *private, struct sk_buff *skb,
				 const struct nf_hook_state *state)
{
	struct rtl_wifi_port *port = private;
	struct sk_buff *copy;
	__be16 protocol = skb->protocol;
	unsigned int offset = 0;
	int ret;

	if (wifi_miss_test_and_clear(skb))
		return NF_ACCEPT;
	if (!rtl9617c_ni_wifi_enabled(wifi_ni) || skb_is_gso(skb) ||
	    skb->ip_summed == CHECKSUM_PARTIAL || skb_mac_header_len(skb) != ETH_HLEN ||
	    is_multicast_ether_addr(eth_hdr(skb)->h_dest))
		return NF_ACCEPT;
	if (protocol == htons(ETH_P_PPP_SES)) {
		u8 header[8], *pppoe = skb_header_pointer(skb, 0, sizeof(header), header);
		unsigned int ppp;

		if (!pppoe || pppoe[0] != 0x11 || pppoe[1])
			return NF_ACCEPT;
		ppp = get_unaligned_be16(pppoe + 6);
		if (ppp != PPP_IP && ppp != PPP_IPV6)
			return NF_ACCEPT;
		protocol = htons(ppp == PPP_IP ? ETH_P_IP : ETH_P_IPV6);
		offset = sizeof(header);
	}
	if (protocol == htons(ETH_P_IP)) {
		struct iphdr header, *ip = skb_header_pointer(skb, offset, sizeof(header), &header);

		if (!ip || (ip->protocol != IPPROTO_TCP && ip->protocol != IPPROTO_UDP))
			return NF_ACCEPT;
	} else if (protocol == htons(ETH_P_IPV6)) {
		struct ipv6hdr header, *ip = skb_header_pointer(skb, offset, sizeof(header), &header);

		if (!ip || (ip->nexthdr != IPPROTO_TCP && ip->nexthdr != IPPROTO_UDP))
			return NF_ACCEPT;
	} else {
		return NF_ACCEPT;
	}

	if (!skb_vlan_tag_present(skb)) {
		skb_push(skb, ETH_HLEN);
		ret = rtl9617c_ni_wifi_lookup(wifi_ni, skb, port->id);
		if (!ret)
			return NF_STOLEN;
		skb_pull(skb, ETH_HLEN);
		return NF_ACCEPT;
	}

	copy = skb_copy_expand(skb, ETH_HLEN + VLAN_HLEN, 0, GFP_ATOMIC);
	if (!copy)
		return NF_ACCEPT;
	skb_push(copy, ETH_HLEN);
	memcpy(copy->data, skb_mac_header(skb), ETH_HLEN);
	skb_reset_mac_header(copy);
	if (skb_vlan_tag_present(copy)) {
		copy = __vlan_hwaccel_push_inside(copy);
		if (!copy)
			return NF_ACCEPT;
	}
	ret = rtl9617c_ni_wifi_lookup(wifi_ni, copy, port->id);
	if (ret) {
		kfree_skb(copy);
		return NF_ACCEPT;
	}
	consume_skb(skb);
	return NF_STOLEN;
}

static void wifi_receive(struct rtl9617c_ni_wifi_endpoint *endpoint,
			 struct napi_struct *napi, struct sk_buff *skb,
			 bool forwarded)
{
	skb_reset_mac_header(skb);
	if (forwarded) {
		int depth = ETH_HLEN;

		skb->protocol = eth_hdr(skb)->h_proto;
		__vlan_get_protocol(skb, skb->protocol, &depth);
		skb_set_network_header(skb, depth);
		dev_queue_xmit(skb);
	} else {
		long drops;

		skb->protocol = eth_type_trans(skb, endpoint->netdev);
		if (!wifi_miss_set(skb)) {
			drops = atomic_long_inc_return(&wifi_miss_drops);
			dev_warn_ratelimited(&endpoint->netdev->dev,
					     "skb ext alloc failed, frame dropped (%ld)\n",
					     drops);
			dev_kfree_skb_any(skb);
			return;
		}
		napi_gro_receive(napi, skb);
	}
}

static struct rtl_wifi_port *wifi_port(struct net_device *netdev)
{
	struct rtl_wifi_port *port;

	list_for_each_entry(port, &wifi_ports, list)
		if (port->endpoint.netdev == netdev)
			return port;
	return NULL;
}

static int wifi_hook(struct rtl_wifi_port *port)
{
	struct net_device *netdev = port->endpoint.netdev;
	int ret = nf_register_net_hook(dev_net(netdev), &port->hook);

	if (ret)
		return ret;
	port->hooked = true;
	return 0;
}

static int wifi_add(struct net_device *netdev)
{
	struct rtl_wifi_port *port;
	int ret;

	port = wifi_port(netdev);
	if (port)
		return port->hooked ? 0 : wifi_hook(port);

	port = kvzalloc(sizeof(*port), GFP_KERNEL);
	if (!port)
		return -ENOMEM;
	port->endpoint.netdev = netdev;
	port->endpoint.receive = wifi_receive;
	ret = rtl9617c_ni_wifi_attach(wifi_ni, &port->endpoint);
	if (ret < 0) {
		kvfree(port);
		return ret;
	}
	port->id = ret;
	port->hook = (struct nf_hook_ops){
		.hook = wifi_ingress,
		.priv = port,
		.dev = netdev,
		.pf = NFPROTO_NETDEV,
		.hooknum = NF_NETDEV_INGRESS,
		.priority = INT_MIN,
	};
	ret = wifi_hook(port);
	if (ret) {
		rtl9617c_ni_wifi_detach(wifi_ni, port->id);
		rtl9617c_ni_fe_remove_port(wifi_ni, netdev);
		kvfree(port);
		return ret;
	}
	list_add_tail(&port->list, &wifi_ports);
	netdev_info(netdev, "native NE Wi-Fi interface ID%u registered\n", port->id);
	return 0;
}

static void wifi_del(struct rtl_wifi_port *port)
{
	int ret;

	if (port->hooked) {
		nf_unregister_net_hook(dev_net(port->endpoint.netdev), &port->hook);
		port->hooked = false;
	}
	ret = rtl9617c_ni_wifi_detach(wifi_ni, port->id);
	if (ret)
		netdev_warn(port->endpoint.netdev,
			    "NI Wi-Fi detach reported %d, port released\n", ret);
	list_del(&port->list);
	kvfree_rcu_mightsleep(port);
}

static bool wifi_iftype_supported(const struct net_device *netdev)
{
	return netdev->ieee80211_ptr &&
	       (netdev->ieee80211_ptr->iftype == NL80211_IFTYPE_AP ||
		netdev->ieee80211_ptr->iftype == NL80211_IFTYPE_STATION);
}

static int wifi_event(struct notifier_block *notifier, unsigned long event,
		      void *ptr)
{
	struct net_device *netdev = netdev_notifier_info_to_dev(ptr);
	struct device *ni = READ_ONCE(wifi_ni);
	struct rtl_wifi_port *port;
	bool supported;
	int ret;

	if (!ni || !netdev->ieee80211_ptr)
		return NOTIFY_DONE;
	supported = wifi_iftype_supported(netdev);
	if (event == NETDEV_DOWN || event == NETDEV_UNREGISTER ||
	    (event == NETDEV_UP && !supported)) {
		port = wifi_port(netdev);
		if (port)
			wifi_del(port);
		if (event == NETDEV_UNREGISTER ||
		    (event == NETDEV_UP && !wifi_port(netdev)))
			rtl9617c_ni_fe_remove_port(ni, netdev);
	} else if (supported && (event == NETDEV_REGISTER || event == NETDEV_UP)) {
		ret = wifi_add(netdev);
		if (ret)
			netdev_err(netdev, "native NE Wi-Fi registration failed: %d\n", ret);
	}
	return NOTIFY_DONE;
}

static struct notifier_block wifi_notifier = {
	.notifier_call = wifi_event,
	.priority = 1,
};

int rtl_wifi_start(struct device *ni)
{
	int ret;

	if (!wifi_registered) {
		ret = register_netdevice_notifier(&wifi_notifier);
		if (ret)
			return ret;
		wifi_registered = true;
	}
	if (ni) {
		rtnl_lock();
		WRITE_ONCE(wifi_ni, ni);
		rtnl_unlock();
	}
	return 0;
}
EXPORT_SYMBOL_GPL(rtl_wifi_start);

void rtl_wifi_stop(void)
{
	struct rtl_wifi_port *port, *next;
	struct device *ni;

	if (wifi_registered) {
		unregister_netdevice_notifier(&wifi_notifier);
		wifi_registered = false;
	}
	rtnl_lock();
	ni = READ_ONCE(wifi_ni);
	list_for_each_entry_safe(port, next, &wifi_ports, list) {
		struct net_device *netdev = port->endpoint.netdev;

		wifi_del(port);
		if (ni && netdev)
			rtl9617c_ni_fe_remove_port(ni, netdev);
	}
	WRITE_ONCE(wifi_ni, NULL);
	rtnl_unlock();
}
EXPORT_SYMBOL_GPL(rtl_wifi_stop);

int rtl9617c_wifi_setup_tc(struct net_device *netdev, enum tc_setup_type type,
			   void *data)
{
	struct flow_block_offload *block = data;
	struct device *ni = READ_ONCE(wifi_ni);

	if (!ni || type != TC_SETUP_FT)
		return -EOPNOTSUPP;
	if (block->command == FLOW_BLOCK_BIND &&
	    !wifi_iftype_supported(netdev))
		return -EOPNOTSUPP;
	return rtl9617c_ni_fe_setup_tc(ni, netdev, type, data);
}
EXPORT_SYMBOL_GPL(rtl9617c_wifi_setup_tc);

int rtl9617c_wifi_peer_route(struct net_device *netdev, const u8 *address,
			     unsigned int destination)
{
	struct device *ni = READ_ONCE(wifi_ni);

	if (!ni)
		return -ENODEV;
	return rtl9617c_ni_wifi_peer_route(ni, netdev, address, destination);
}
EXPORT_SYMBOL_GPL(rtl9617c_wifi_peer_route);

int rtl9617c_wifi_id(struct net_device *netdev)
{
	struct device *ni = READ_ONCE(wifi_ni);

	if (!ni)
		return -ENODEV;
	return rtl9617c_ni_wifi_id(ni, netdev);
}
EXPORT_SYMBOL_GPL(rtl9617c_wifi_id);

static int __init rtl_wifi_init(void)
{
	return rtl_wifi_start(NULL);
}

static void __exit rtl_wifi_exit(void)
{
	rtl_wifi_stop();
}

module_init(rtl_wifi_init);
module_exit(rtl_wifi_exit);
MODULE_DESCRIPTION("Realtek RTL9617C Wi-Fi hardware data path");
MODULE_LICENSE("GPL");
