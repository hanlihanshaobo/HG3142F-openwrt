// SPDX-License-Identifier: GPL-2.0-or-later
/* EPON business netdev: transmit path, address handling and TC offload hook. */
#include <linux/etherdevice.h>
#include <linux/math64.h>
#include <linux/netdevice.h>
#include <linux/rcupdate.h>
#include <linux/rtnetlink.h>
#include <net/pkt_cls.h>
#include <net/pkt_sched.h>
#include "pon/pon.h"
#include "pon/pon_priv.h"
#include "rtl9617c_ni.h"
#include "pon/epon/epon.h"
#include "pon/pon_debug.h"

extern int rtl_data_queue;

static unsigned int rtl_epon_tx_queue(const struct sk_buff *skb,
				      unsigned int queues)
{
	int forced = READ_ONCE(rtl_data_queue);
	unsigned int cos;

	if (forced >= 0)
		return (unsigned int)forced & (queues - 1);

	cos = skb->priority & RTL_NI_HDR_COS_MASK;
	if (queues < RTL_EPON_QUEUES_LOW_LLID)
		return cos >> 1;
	return cos;
}

static netdev_tx_t rtl_data_transmit(struct sk_buff *skb, struct net_device *dev)
{
	struct rtl_oam_port *port = netdev_priv(dev);
	struct rtl9617c_pon *pon = port->pon;
	unsigned int queues, queue, data_ldpid;
	u8 prefix[RTL_OAM_PREFIX_BYTES];
	struct rtl9617c_ni_frame frame = {
		.header_high = RTL_NI_HEADER_HIGH_OAM,
	};

	if (!rtl_pon_mode_is_epon(READ_ONCE(pon->mode)))
		return rtl_pon_itu_data_transmit(pon, skb, dev);

	queues = READ_ONCE(pon->llid_count) > RTL_EPON_QUEUE_SPLIT_LLIDS ?
		 RTL_EPON_QUEUES_HIGH_LLID : RTL_EPON_QUEUES_LOW_LLID;
	queue = rtl_epon_tx_queue(skb, queues);
	/* rtl9617c_ni_fe_add_port() registers this netdev as
	 * (source 7, destination 32 + llid, id llid), so a frame for it must
	 * carry ldpid = 32 + llid; putting the bare LLID there leaves the
	 * fabric with no destination rule and the frame never reaches the
	 * PON. The OAM control netdev instead uses LDPID 15. */
	data_ldpid = (RTL_NI_HDR_DATA_LDPID_BASE + port->llid) &
		     RTL_NI_HDR_LDPID_MASK;
	/* Data frames reuse the OAM control container because the PUC only
	 * strips the internal Ethernet header on that path; a bare Ethernet
	 * frame leaves the NI without a container. */
	frame.header_low = rtl9617c_ni_header_low(data_ldpid, queue);
	rtl_oam_prefix(prefix, port->llid);
	frame.prefix = prefix;
	frame.prefix_length = RTL_OAM_PREFIX_BYTES;
	frame.oam = true;

	if (!netif_carrier_ok(dev) || skb->len < ETH_HLEN ||
	    skb->len > RTL_EPON_MAX_FRAME_BYTES) {
		dev->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	return rtl9617c_ni_transmit(pon->ni_dev, dev, skb, &frame);
}

const struct net_device_ops rtl_oam_ops = {
	.ndo_open = rtl_oam_open,
	.ndo_stop = rtl_oam_stop,
	.ndo_start_xmit = rtl_oam_transmit,
	.ndo_validate_addr = eth_validate_addr,
};

static int rtl_data_set_address(struct net_device *dev, void *address)
{
	struct rtl_oam_port *port = netdev_priv(dev);
	int ret = eth_mac_addr(dev, address);

	if (!ret)
		port->mac_configured = true;
	return ret;
}

static int rtl_data_setup_tc(struct net_device *dev, enum tc_setup_type type, void *data)
{
	struct rtl_oam_port *port = netdev_priv(dev);

	if (type == TC_SETUP_QDISC_TBF) {
		struct tc_tbf_qopt_offload *tbf = data;
		struct rtl9617c_pon *pon = port->pon;
		u64 kbps;
		int ret = 0;

		if (!tbf || tbf->parent != TC_H_ROOT || port->llid >= 32)
			return -EOPNOTSUPP;
		mutex_lock(&pon->lock);
		switch (tbf->command) {
		case TC_TBF_REPLACE:
			if (pon->tbf_handle &&
			    pon->tbf_ifindex != dev->ifindex) {
				ret = -EBUSY;
				break;
			}
			kbps = max_t(u64,
				     div_u64(tbf->replace_params.rate.rate_bytes_ps * 8ULL,
					     1000ULL),
				     1ULL);
			ret = rtl_puc_aggregate_shaper_set(pon, true, kbps,
							   tbf->replace_params.max_size);
			if (!ret) {
				pon->tbf_handle = tbf->handle;
				pon->tbf_ifindex = dev->ifindex;
			}
			break;
		case TC_TBF_DESTROY:
			if (tbf->handle != pon->tbf_handle ||
			    pon->tbf_ifindex != dev->ifindex)
				break;
			pon->tbf_handle = 0;
			pon->tbf_ifindex = 0;
			ret = rtl_puc_aggregate_shaper_set(pon, false, 0, 0);
			break;
		default:
			ret = -EOPNOTSUPP;
			break;
		}
		mutex_unlock(&pon->lock);
		return ret;
	}

	if (type == TC_SETUP_QDISC_ETS) {
		const struct rtl_dq_io io = {
			port->pon, rtl_puc_bp_read, rtl_puc_bp_write,
			rtl_puc_bp_access
		};
		struct tc_ets_qopt_offload *ets = data;
		u8 weights[8] = { };
		int ret = 0;

		if (!ets || port->llid >= 32)
			return -EOPNOTSUPP;
		mutex_lock(&port->pon->lock);
		if (!rtl_pon_mode_is_epon(READ_ONCE(port->pon->mode)) ||
		    !rtl_pon_puc_ready(port->pon) ||
		    rtl_pon_rd(port->pon, VOQ_MODE) != 0) {
			mutex_unlock(&port->pon->lock);
			return -EOPNOTSUPP;
		}
		switch (ets->command) {
		case TC_ETS_REPLACE:
			if (ets->parent != TC_H_ROOT &&
			    (!port->pon->tbf_handle ||
			     port->pon->tbf_ifindex != dev->ifindex ||
			     ets->parent !=
			     TC_H_MAKE(port->pon->tbf_handle, 1))) {
				ret = -EOPNOTSUPP;
				break;
			}
			ret = rtl9617c_ni_ets_to_weights(ets, weights);
			if (ret)
				break;
			if (port->pon->gpon_drain.phase ||
			    port->pon->xgpon_recovery_phase) {
				ret = -EBUSY;
			} else if (!port->pon->puc_configured) {
				ret = -EOPNOTSUPP;
			} else {
				u32 en_mask = rtl_pon_rd(port->pon,
							 VALID_VOQ0 - (port->llid / 4) * 4);
				unsigned int enabled = (en_mask >> ((port->llid % 4) * 8)) & 0xffU;

				ret = rtl_itu_puc_schedule(&io, port->llid,
							   enabled ? enabled : 0xffU,
							   weights);
				if (!ret) {
					port->ets_handle = ets->handle;
					port->ets_parent = ets->parent;
				}
			}
			break;
		case TC_ETS_DESTROY:
			if (!port->ets_handle ||
			    ets->handle != port->ets_handle ||
			    ets->parent != port->ets_parent)
				break;
			port->ets_handle = 0;
			port->ets_parent = 0;
			if (!port->pon->gpon_drain.phase &&
			    !port->pon->xgpon_recovery_phase &&
			    port->pon->puc_configured) {
				u32 en_mask = rtl_pon_rd(port->pon,
							 VALID_VOQ0 - (port->llid / 4) * 4);
				unsigned int enabled = (en_mask >> ((port->llid % 4) * 8)) & 0xffU;

				ret = rtl_itu_puc_schedule(&io, port->llid,
							   enabled ? enabled : 0xffU,
							   weights);
			}
			break;
		default:
			ret = -EOPNOTSUPP;
			break;
		}
		mutex_unlock(&port->pon->lock);
		return ret;
	}

	if (type == TC_SETUP_BLOCK || type == TC_SETUP_CLSFLOWER) {
		if (port->llid)
			return -EOPNOTSUPP;
		return rtl9617c_ni_pon_setup_tc(port->pon->ni_dev, type, data);
	}

	return rtl9617c_ni_fe_setup_tc(port->pon->ni_dev, dev, type, data);
}

static netdev_features_t rtl_data_fix_features(struct net_device *dev,
					       netdev_features_t features)
{
	return (features & ~RTL9617C_NI_TX_OFFLOAD_FEATURES) |
	       (features & rtl9617c_ni_tx_offload_features());
}

static netdev_features_t rtl_data_features_check(struct sk_buff *skb,
						 struct net_device *dev,
						 netdev_features_t features)
{
	struct rtl_oam_port *port = netdev_priv(dev);

	if (rtl_pon_mode_is_epon(READ_ONCE(port->pon->mode)))
		return features & ~(NETIF_F_GSO_MASK | NETIF_F_CSUM_MASK);
	if (skb_has_frag_list(skb))
		features &= ~(NETIF_F_GSO_MASK | NETIF_F_SG);
	if (skb_shinfo(skb)->nr_frags > MAX_SKB_FRAGS)
		features &= ~NETIF_F_GSO_MASK;
	if (skb_is_gso(skb) &&
	    (skb->encapsulation || skb->len > rtl9617c_ni_tx_gso_max()))
		features &= ~NETIF_F_GSO_MASK;
	if ((features & (NETIF_F_GSO_MASK | NETIF_F_CSUM_MASK)) &&
	    (skb_is_gso(skb) || skb->ip_summed == CHECKSUM_PARTIAL) &&
	    rtl_pon_itu_evto_unsupported(port->pon, dev, skb))
		features &= ~(NETIF_F_GSO_MASK | NETIF_F_CSUM_MASK);
	return features;
}

static void rtl_data_get_stats64(struct net_device *dev,
				 struct rtnl_link_stats64 *stats)
{
	struct rtl_oam_port *port = netdev_priv(dev);

	if (!port->llid) {
		rtl_pon_mib_get_stats64(port->pon, dev, stats);
		return;
	}
	netdev_stats_to_stats64(stats, &dev->stats);
}

const struct net_device_ops rtl_data_ops = {
	.ndo_setup_tc = rtl_data_setup_tc,
	.ndo_open = rtl_oam_open,
	.ndo_stop = rtl_oam_stop,
	.ndo_start_xmit = rtl_data_transmit,
	.ndo_fix_features = rtl_data_fix_features,
	.ndo_features_check = rtl_data_features_check,
	.ndo_set_mac_address = rtl_data_set_address,
	.ndo_validate_addr = eth_validate_addr,
	.ndo_get_stats64 = rtl_data_get_stats64,
};

void rtl_pon_data_address(struct rtl9617c_pon *pon)
{
	unsigned int i;

	ASSERT_RTNL();
	lockdep_assert_held(&pon->control_lock);
	for (i = 0; i < 32; i++) {
		struct net_device *dev = rtnl_dereference(pon->data_devices[i]);

		if (dev && !((struct rtl_oam_port *)netdev_priv(dev))->mac_configured)
			rtl_port_address(dev, pon->onu_mac, i);
	}
}
