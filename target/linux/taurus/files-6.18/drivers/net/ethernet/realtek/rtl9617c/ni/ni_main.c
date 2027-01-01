// SPDX-License-Identifier: GPL-2.0-or-later
#include <linux/bitfield.h>
#include <linux/bsearch.h>
#include <linux/cpumask.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_net.h>
#include <linux/platform_device.h>
#include <linux/rtnetlink.h>
#include <linux/smp.h>
#include <linux/unaligned.h>

#include "ni.h"
#include "ni_ext.h"
#include "fe/fe.h"

#define L2TM_QM_EQ_INIT			(RTL_L2TM_QM_EQ1_EN | \
					 FIELD_PREP(RTL_L2TM_QM_EQ1_PRVT, 29) | \
					 FIELD_PREP(RTL_L2TM_QM_EQ1_BUFNUM, 4))
#define L2TM_QM_PRVT_DEFAULT		29
#define L2TM_QM_GLOB_BUF_INIT		(FIELD_PREP(RTL_L2TM_QM_GLOB_NONCONG, 2048) | \
					 RTL_L2TM_QM_GLOB_DROP_EN | \
					 FIELD_PREP(RTL_L2TM_QM_GLOB_NODROP, 33))
#define L2TM_ES_CPU_PORT		14
#define PORT_RX_CTRL_MASK		(RTL_NI_PORT_RX_CTRL_BYP_NDRP | \
					 RTL_NI_PORT_RX_CTRL_BYP_EN | \
					 RTL_NI_PORT_RX_CTRL_BYP_DPID)
#define PORT_RX_CTRL_CPU		(RTL_NI_PORT_RX_CTRL_BYP_EN | \
					 FIELD_PREP(RTL_NI_PORT_RX_CTRL_BYP_DPID, 16))
#define GLB_PORT_TO_CPU_DMA		0xf
/*
 * Assert global L2TE XOFF well above L2TM_QM_GLOB_BUF_INIT's 33-buffer
 * no-drop floor (0x21) so ingress PAUSE throttles bursts before L2TM drops
 * frames.
 */
#define L2TE_CB_GLB_LTH_BUFS		1024
#define L2TE_CB_GLB_HTH_BUFS		2048
#define RTL_NI_GLB_PKT_LEN_CFG		0xa034
#define RTL_NI_GLB_MIN_PKT_LEN		GENMASK(25, 16)
#define RTL_NI_GLB_MAX_PKT_LEN		GENMASK(13, 0)
#define RTL_NI_GLB_SF_PKT_LEN_CFG	0xa038
#define RTL_NI_XGE_MAC_FRAME_LEN_MAX	0xb230
#define RTL_NI_XGE_MAX_FRAME_LEN_MASK	GENMASK(15, 0)
#define RTL_NI_PKT_MIN_BYTES		64U

static const struct regmap_range rtl_ni_readable_ranges[] = {
	regmap_reg_range(0x1000, 0x1064),
	regmap_reg_range(0x1100, 0x1238),
	regmap_reg_range(0x1300, 0x1320),
	regmap_reg_range(0x1400, 0x1428),
	regmap_reg_range(0x1500, 0x1584),
	regmap_reg_range(0x1600, 0x1658),
	regmap_reg_range(0x1700, 0x178c),
	regmap_reg_range(0x1900, 0x190c),
	regmap_reg_range(0x1a00, 0x1a24),
	regmap_reg_range(0x1b00, 0x1b58),
	regmap_reg_range(0x1c00, 0x1cbc),
	regmap_reg_range(0x1e00, 0x1e20),
	regmap_reg_range(0x1f00, 0x1f50),
	regmap_reg_range(0x2000, 0x2024),
	regmap_reg_range(0x2100, 0x21b4),
	regmap_reg_range(0x2200, 0x22a8),
	regmap_reg_range(0x2300, 0x2430),
	regmap_reg_range(0x2500, 0x25f8),
	regmap_reg_range(0x2700, 0x2750),
	regmap_reg_range(0x2800, 0x2838),
	regmap_reg_range(0x2900, 0x2924),
	regmap_reg_range(0x2980, 0x2988),
	regmap_reg_range(0x29c0, 0x29c8),
	regmap_reg_range(0x2a00, 0x2a08),
	regmap_reg_range(0x2a40, 0x2a48),
	regmap_reg_range(0x2a80, 0x2a88),
	regmap_reg_range(0x2ac0, 0x2ac8),
	regmap_reg_range(0x2b00, 0x2b08),
	regmap_reg_range(0x2b40, 0x2b48),
	regmap_reg_range(0x2b80, 0x2b88),
	regmap_reg_range(0x2bc0, 0x2bc8),
	regmap_reg_range(0x2c00, 0x2c08),
	regmap_reg_range(0x2c40, 0x2c48),
	regmap_reg_range(0x2c80, 0x2c88),
	regmap_reg_range(0x2cc0, 0x2cc8),
	regmap_reg_range(0x2d00, 0x2eec),
	regmap_reg_range(0x2f00, 0x2f5c),
	regmap_reg_range(0x3000, 0x315c),
	regmap_reg_range(0x3200, 0x3348),
	regmap_reg_range(0x3380, 0x33cc),
	regmap_reg_range(0x3400, 0x3444),
	regmap_reg_range(0x3480, 0x3488),
	regmap_reg_range(0x3500, 0x36cc),
	regmap_reg_range(0x3700, 0x3ab0),
	regmap_reg_range(0x3c80, 0x3c8c),
	regmap_reg_range(0x4000, 0x415c),
	regmap_reg_range(0x4200, 0x4348),
	regmap_reg_range(0x4380, 0x43cc),
	regmap_reg_range(0x4400, 0x4444),
	regmap_reg_range(0x4480, 0x4488),
	regmap_reg_range(0x4500, 0x46cc),
	regmap_reg_range(0x4700, 0x4ab0),
	regmap_reg_range(0x4c80, 0x4c8c),
	regmap_reg_range(0x5000, 0x515c),
	regmap_reg_range(0x5200, 0x5348),
	regmap_reg_range(0x5380, 0x53cc),
	regmap_reg_range(0x5400, 0x5444),
	regmap_reg_range(0x5480, 0x5488),
	regmap_reg_range(0x5500, 0x56cc),
	regmap_reg_range(0x5700, 0x5ab0),
	regmap_reg_range(0x5c80, 0x5c8c),
	regmap_reg_range(0x6000, 0x600c),
	regmap_reg_range(0x6100, 0x6974),
	regmap_reg_range(0x7000, 0x72fc),
	regmap_reg_range(0x9000, 0x91ac),
	regmap_reg_range(0x9300, 0x9344),
	regmap_reg_range(0x9380, 0x93b8),
	regmap_reg_range(0x9400, 0x9420),
	regmap_reg_range(0x9480, 0x948c),
	regmap_reg_range(0x94c0, 0x94cc),
	regmap_reg_range(0x9500, 0x96e8),
	regmap_reg_range(0x9700, 0x9760),
	regmap_reg_range(0x9800, 0x9c68),
	regmap_reg_range(0xa000, 0xa58c),
	regmap_reg_range(0xa5c0, 0xa630),
	regmap_reg_range(0xa650, 0xa6c0),
	regmap_reg_range(0xa6e0, 0xa750),
	regmap_reg_range(0xa770, 0xa7e0),
	regmap_reg_range(0xa800, 0xa870),
	regmap_reg_range(0xa890, 0xa900),
	regmap_reg_range(0xa920, 0xa948),
	regmap_reg_range(0xa960, 0xa988),
	regmap_reg_range(0xa9a0, 0xa9c8),
	regmap_reg_range(0xa9e0, 0xaa08),
	regmap_reg_range(0xaa20, 0xaa50),
	regmap_reg_range(0xaa60, 0xaa9c),
	regmap_reg_range(0xaf00, 0xaf2c),
	regmap_reg_range(0xaf40, 0xaf8c),
	regmap_reg_range(0xafa0, 0xb12c),
	regmap_reg_range(0xb140, 0xb158),
	regmap_reg_range(0xb160, 0xb178),
	regmap_reg_range(0xb180, 0xb19c),
	regmap_reg_range(0xb200, 0xb28c),
	regmap_reg_range(0xb2a0, 0xb2ac),
	regmap_reg_range(0xc000, 0xc58c),
	regmap_reg_range(0xc5c0, 0xc630),
	regmap_reg_range(0xc650, 0xc6c0),
	regmap_reg_range(0xc6e0, 0xc750),
	regmap_reg_range(0xc770, 0xc7e0),
	regmap_reg_range(0xc800, 0xc870),
	regmap_reg_range(0xc890, 0xc900),
	regmap_reg_range(0xc920, 0xc948),
	regmap_reg_range(0xc960, 0xc988),
	regmap_reg_range(0xc9a0, 0xc9c8),
	regmap_reg_range(0xc9e0, 0xca08),
	regmap_reg_range(0xca20, 0xca50),
	regmap_reg_range(0xca60, 0xca9c),
	regmap_reg_range(0xcf00, 0xcf2c),
	regmap_reg_range(0xcf40, 0xcf8c),
	regmap_reg_range(0xcfa0, 0xd12c),
	regmap_reg_range(0xd140, 0xd158),
	regmap_reg_range(0xd160, 0xd178),
	regmap_reg_range(0xd180, 0xd19c),
	regmap_reg_range(0xd200, 0xd28c),
	regmap_reg_range(0xd2a0, 0xd2ac),
	regmap_reg_range(0xe000, 0xe0b4),
	regmap_reg_range(0xf000, 0xf0b4),
};

static int rtl_ni_range_cmp(const void *key, const void *elt)
{
	unsigned int reg = *(const unsigned int *)key;
	const struct regmap_range *range = elt;

	if (reg < range->range_min)
		return -1;
	return reg > range->range_max;
}

static bool rtl_ni_readable_reg(struct device *dev, unsigned int reg)
{
	return bsearch(&reg, rtl_ni_readable_ranges,
		       ARRAY_SIZE(rtl_ni_readable_ranges),
		       sizeof(*rtl_ni_readable_ranges), rtl_ni_range_cmp);
}

static const struct regmap_config rtl_ni_regmap_config = {
	.reg_bits = 32,
	.val_bits = 32,
	.reg_stride = 4,
	.max_register = RTL_NI_MAX_REGISTER,
	.readable_reg = rtl_ni_readable_reg,
	.fast_io = true,
};

/* Caller holds ni->rx_lock with IRQs saved/disabled. */
static void rtl_ni_irq_enable(struct rtl9617c_ni *ni, unsigned int cpu,
			      bool enable)
{
	u32 mask = RTL_QM_EPP64_P_INT_EN(cpu);

	rtl_ni_rmw(ni, RTL_QM_EPP64_P3_0_INT_EN, mask, enable ? mask : 0);
}

static bool rtl_ni_is_port_dev(const struct rtl9617c_ni *ni,
			       const struct net_device *dev)
{
	unsigned int id;

	for (id = 0; id < RTL_NI_PORTS; id++) {
		const struct rtl9617c_ni_port *port = READ_ONCE(ni->ports[id]);

		if (port && port->dev == dev)
			return true;
	}
	return false;
}

/* Caller holds ring->lock. */
static void rtl_ni_wake_ring(struct rtl9617c_ni *ni, struct rtl_ni_dma_ring *ring)
{
	struct rtl9617c_ni_endpoint *endpoint;
	unsigned int id, q = ring->id;
	int old;

	ring->stopped = false;
	for (id = 0; id < RTL_NI_PORTS; id++) {
		struct rtl9617c_ni_port *port = READ_ONCE(ni->ports[id]);

		if (port && netif_running(port->dev) &&
		    q < port->dev->num_tx_queues)
			netif_tx_wake_queue(netdev_get_tx_queue(port->dev, q));
	}

	old = atomic_fetch_andnot(BIT(q), &ni->pon_stopped_mask);
	if ((old & BIT(q)) && !(old & ~BIT(q))) {
		rcu_read_lock();
		endpoint = rcu_dereference(ni->pon);
		if (endpoint)
			endpoint->wake(endpoint);
		rcu_read_unlock();
	}
}

/* Caller holds ring->lock. */
static void rtl_ni_stop_ring(struct rtl9617c_ni *ni, struct rtl_ni_dma_ring *ring,
			     struct net_device *dev)
{
	unsigned int id, q = ring->id;

	ring->stopped = true;
	for (id = 0; id < RTL_NI_PORTS; id++) {
		struct rtl9617c_ni_port *port = READ_ONCE(ni->ports[id]);

		if (port && netif_running(port->dev) &&
		    q < port->dev->num_tx_queues)
			netif_tx_stop_queue(netdev_get_tx_queue(port->dev, q));
	}
	if (dev && !rtl_ni_is_port_dev(ni, dev)) {
		atomic_or(BIT(q), &ni->pon_stopped_mask);
		netif_stop_queue(dev);
	}
}

/* True while a TX ring or RX queue still needs rtl_ni_timer() to run. */
static bool rtl_ni_timer_work_pending(struct rtl9617c_ni *ni)
{
	unsigned int i;

	for (i = 0; i < ni->dma.num_rings; i++) {
		const struct rtl_ni_dma_ring *ring = &ni->dma.rings[i];

		if (READ_ONCE(ring->stopped) || READ_ONCE(ring->zc_skbs))
			return true;
	}
	for (i = 0; i < ni->qm.num_rxq; i++)
		if (READ_ONCE(ni->qm.rxq[i].refill.pending))
			return true;
	return false;
}

static void rtl_ni_kick_timer(struct rtl9617c_ni *ni)
{
	unsigned long flags;

	/* Pairs with the final idle handshake in rtl_ni_timer(). */
	smp_mb();
	if (READ_ONCE(ni->timer_armed) || READ_ONCE(ni->tx_closing))
		return;

	spin_lock_irqsave(&ni->timer_lock, flags);
	/*
	 * timer_armed is only cleared by rtl_ni_timer() under timer_lock, once
	 * it has re-checked for pending work.  Do not test hrtimer_active()
	 * here: while the callback is still returning it is active, and a
	 * producer that stopped a ring after the callback scanned it would
	 * skip arming and the callback would then return HRTIMER_NORESTART,
	 * leaving the ring stopped until the netdev watchdog fires.
	 * Re-arming from here is safe because rtl_ni_timer() never calls
	 * hrtimer_forward_now() once a producer owns timer_armed.
	 */
	if (!ni->tx_closing && !ni->timer_armed) {
		WRITE_ONCE(ni->timer_armed, true);
		hrtimer_start(&ni->timer, ns_to_ktime(RTL_NI_TX_TIMER_NS),
			      HRTIMER_MODE_REL_SOFT);
	}
	spin_unlock_irqrestore(&ni->timer_lock, flags);
}

static void rtl_ni_tx_rings_lock(struct rtl9617c_ni *ni, unsigned long *flags)
{
	unsigned int q;

	local_irq_save(*flags);
	for (q = 0; q < ni->dma.num_rings; q++)
		spin_lock_nested(&ni->dma.rings[q].lock, q);
}

static void rtl_ni_tx_rings_unlock(struct rtl9617c_ni *ni, unsigned long flags)
{
	int q;

	for (q = ni->dma.num_rings - 1; q >= 0; q--)
		spin_unlock(&ni->dma.rings[q].lock);
	local_irq_restore(flags);
}

static enum hrtimer_restart rtl_ni_timer(struct hrtimer *timer)
{
	struct rtl9617c_ni *ni = container_of(timer, struct rtl9617c_ni, timer);
	enum hrtimer_restart restart = HRTIMER_NORESTART;
	bool need_restart = false, stuck_detected = false;
	unsigned int c, q;
	unsigned long flags;

	if (READ_ONCE(ni->tx_closing)) {
		WRITE_ONCE(ni->timer_armed, false);
		return HRTIMER_NORESTART;
	}

	/*
	 * timer_armed stays true while the callback scans: producers that stop
	 * a ring meanwhile skip arming and rely on the final re-check below.
	 */
	for (c = 0; c < ni->qm.num_rxq; c++) {
		struct rtl_ni_rxq *rxq = &ni->qm.rxq[c];

		if (READ_ONCE(rxq->refill.pending))
			napi_schedule(&rxq->napi);
	}

	for (q = 0; q < ni->dma.num_rings; q++) {
		struct rtl_ni_dma_ring *ring = &ni->dma.rings[q];

		spin_lock_irqsave(&ring->lock, flags);
		if (ring->stopped || ring->zc_skbs) {
			bool zc_pending = rtl_ni_dma_ring_reclaim_timer(&ni->dma,
									ring);
			unsigned int hw = rtl_ni_dma_ring_hw_read(&ni->dma,
								  ring);
			unsigned int pending = (ring->head - hw) &
					       RTL_NI_DMA_MASK;

			if (pending >= 48 && hw == ring->last_hw) {
				u32 dbg0 = rtl_ni_dma_debug0(&ni->dma);

				if (rtl_ni_dma_is_stuck(&ni->dma)) {
					if (++ring->stuck_ticks >= 50) {
						ring->stuck_ticks = 0;
						stuck_detected = true;
					}
				} else if (dbg0) {
					if (++ring->stuck_ticks >= 2500) {
						ring->stuck_ticks = 0;
						ring->stuck_long = true;
						stuck_detected = true;
					}
				} else {
					ring->stuck_ticks = 0;
				}
			} else {
				ring->last_hw = hw;
				ring->stuck_ticks = 0;
				ring->stuck_long = false;
			}

			if (ring->stopped) {
				if (rtl_ni_dma_ring_avail(ring, 1) &&
				    rtl_ni_dma_ring_tso_avail(ring))
					rtl_ni_wake_ring(ni, ring);
				else
					need_restart = true;
			}
			if (zc_pending)
				need_restart = true;
		}
		spin_unlock_irqrestore(&ring->lock, flags);
	}
	if (unlikely(stuck_detected))
		schedule_work(&ni->tx_timeout_work);

	spin_lock_irqsave(&ni->timer_lock, flags);
	if (ni->tx_closing) {
		WRITE_ONCE(ni->timer_armed, false);
	} else if (need_restart) {
		hrtimer_forward_now(timer, ns_to_ktime(RTL_NI_TX_TIMER_NS));
		restart = HRTIMER_RESTART;
	} else {
		/*
		 * Publish "idle" and look once more: a producer that stopped a
		 * ring after we scanned it saw timer_armed == true and did not
		 * arm the timer, so its work is only visible to this re-check.
		 */
		WRITE_ONCE(ni->timer_armed, false);
		smp_mb();
		if (rtl_ni_timer_work_pending(ni)) {
			WRITE_ONCE(ni->timer_armed, true);
			hrtimer_forward_now(timer,
					    ns_to_ktime(RTL_NI_TX_TIMER_NS));
			restart = HRTIMER_RESTART;
		}
	}
	spin_unlock_irqrestore(&ni->timer_lock, flags);
	return restart;
}

netdev_tx_t rtl_ni_xmit_frame(struct rtl9617c_ni *ni, struct net_device *dev,
			      struct sk_buff *skb,
			      const struct rtl9617c_ni_frame *frame)
{
	bool multiq = dev && dev->num_tx_queues > 1;
	unsigned int num_rings = ni->dma.num_rings;
	unsigned int len = skb->len;
	bool is_gso = skb_is_gso(skb);
	bool consumed = false, used_sg = false, need_timer = false;
	struct rtl_ni_dma_ring *ring;
	unsigned long flags;
	unsigned int q;
	u32 lso_para0 = 0;
	int ret;

	if (rtl_ni_try_tx_hook(dev, skb, frame) == 0) {
		if (dev) {
			DEV_STATS_INC(dev, tx_packets);
			DEV_STATS_ADD(dev, tx_bytes, len);
		}
		return NETDEV_TX_OK;
	}

	if (frame->oam || frame->raw_payload || frame->prefix_length > 0 ||
	    num_rings <= 1 || READ_ONCE(rtl_ni_tx_sg))
		q = 0;
	else if (multiq)
		q = skb_get_queue_mapping(skb) % num_rings;
	else
		q = raw_smp_processor_id() % num_rings;

	ret = rtl_ni_dma_prepare_skb(skb, frame, dev ? dev->mtu : ETH_DATA_LEN,
				     &lso_para0);
	if (unlikely(ret)) {
		if (dev)
			DEV_STATS_INC(dev, tx_dropped);
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	ring = &ni->dma.rings[q];
	spin_lock_irqsave(&ring->lock, flags);
	ret = rtl_ni_dma_ring_xmit(&ni->dma, ring, skb, frame,
				   dev ? dev->mtu : ETH_DATA_LEN, lso_para0,
				   &consumed, &used_sg);
	if (ret == -ENOSPC) {
		rtl_ni_stop_ring(ni, ring, dev);
		spin_unlock_irqrestore(&ring->lock, flags);
		rtl_ni_kick_timer(ni);
		return NETDEV_TX_BUSY;
	}
	if (!ret && (!rtl_ni_dma_ring_avail(ring, 1) ||
		     (is_gso && !rtl_ni_dma_ring_tso_avail(ring)))) {
		rtl_ni_dma_ring_reclaim(&ni->dma, ring);
		if (!rtl_ni_dma_ring_avail(ring, 1) ||
		    (is_gso && !rtl_ni_dma_ring_tso_avail(ring))) {
			rtl_ni_stop_ring(ni, ring, dev);
			need_timer = true;
		}
	} else if (!ret && ring->zc_skbs) {
		need_timer = true;
	}
	spin_unlock_irqrestore(&ring->lock, flags);

	if (need_timer)
		rtl_ni_kick_timer(ni);

	if (ret) {
		if (dev)
			DEV_STATS_INC(dev, tx_dropped);
		dev_kfree_skb_any(skb);
	} else {
		if (dev) {
			DEV_STATS_INC(dev, tx_packets);
			DEV_STATS_ADD(dev, tx_bytes, len);
		}
		if (used_sg)
			atomic_long_inc(&ni->tx_sg_pkts);
		else
			atomic_long_inc(&ni->tx_bounce_pkts);
		if (is_gso)
			atomic_long_inc(&ni->tx_tso_pkts);
		if (!consumed)
			dev_consume_skb_any(skb);
	}
	return NETDEV_TX_OK;
}

void rtl_ni_tx_restart(struct rtl9617c_ni *ni)
{
	unsigned long flags;
	unsigned int q;
	bool restarted = false;
	int ret = 0;

	rtl_ni_wifi_pre_dma_reset(ni);

	mutex_lock(&ni->lock);
	if (!ni->engine_started || !ni->users || READ_ONCE(ni->tx_closing)) {
		mutex_unlock(&ni->lock);
		rtl_ni_wifi_post_dma_reset(ni);
		return;
	}
	rtl_ni_tx_rings_lock(ni, &flags);
	rtl_ni_dma_stop(&ni->dma);
	ret = rtl_ni_dma_start(&ni->dma);
	if (!ret) {
		rtl_ni_wifi_rearm_vps(ni);
		for (q = 0; q < ni->dma.num_rings; q++)
			rtl_ni_wake_ring(ni, &ni->dma.rings[q]);
		restarted = true;
	}
	rtl_ni_tx_rings_unlock(ni, flags);
	mutex_unlock(&ni->lock);

	rtl_ni_wifi_post_dma_reset(ni);

	if (ret)
		dev_err(ni->dev, "TX DMA restart failed: %d\n", ret);
	else if (restarted)
		rtl_ni_notify_dma_reset();
}

/*
 * A stopped TX queue whose ring has room again was missed by the wake-up
 * path.  Wake it directly instead of resetting the whole DMA engine, which
 * drops every in-flight frame on all rings and re-arms the PE/WFO VPs.
 * Also skip a redundant reset when an earlier timeout work already cleared
 * every ring and DMA_LSO is not stuck.
 */
static bool rtl_ni_tx_soft_recover(struct rtl9617c_ni *ni)
{
	bool any_still_stopped = false;
	bool any_woken = false;
	bool any_stuck_pending = false;
	bool any_long_stuck = false;
	unsigned long flags;
	unsigned int q;

	for (q = 0; q < ni->dma.num_rings; q++) {
		struct rtl_ni_dma_ring *ring = &ni->dma.rings[q];
		unsigned int hw, pending;

		spin_lock_irqsave(&ring->lock, flags);
		rtl_ni_dma_ring_reclaim(&ni->dma, ring);
		hw = rtl_ni_dma_ring_hw_read(&ni->dma, ring);
		pending = (ring->head - hw) & RTL_NI_DMA_MASK;
		dev_warn_ratelimited(ni->dev,
				     "TX ring %u: head=%u tail=%u hw=%u stopped=%d zc_skbs=%u timer_armed=%d\n",
				     q, ring->head, ring->tail, hw,
				     ring->stopped, ring->zc_skbs,
				     READ_ONCE(ni->timer_armed));
		if (pending >= 48) {
			any_stuck_pending = true;
			if (ring->stuck_long)
				any_long_stuck = true;
		} else {
			ring->stuck_long = false;
		}
		if (ring->stopped) {
			if (rtl_ni_dma_ring_avail(ring, 1) &&
			    rtl_ni_dma_ring_tso_avail(ring)) {
				rtl_ni_wake_ring(ni, ring);
				any_woken = true;
			} else {
				any_still_stopped = true;
			}
		}
		spin_unlock_irqrestore(&ring->lock, flags);
	}

	if (any_still_stopped ||
	    (any_stuck_pending &&
	     (rtl_ni_dma_is_stuck(&ni->dma) || any_long_stuck)))
		return false;

	if (any_woken)
		dev_warn_ratelimited(ni->dev,
				     "TX stall cleared by waking stopped ring, no DMA reset\n");
	else
		dev_warn_ratelimited(ni->dev,
				     "TX timeout skipped: no ring stopped and DMA_LSO not stuck\n");
	return true;
}

static void rtl_ni_tx_timeout_work_fn(struct work_struct *work)
{
	struct rtl9617c_ni *ni = container_of(work, struct rtl9617c_ni,
					      tx_timeout_work);

	if (READ_ONCE(ni->tx_closing))
		return;
	if (rtl_ni_tx_soft_recover(ni)) {
		rtl_ni_kick_timer(ni);
		return;
	}
	rtl_ni_dma_dump_debug(&ni->dma);
	rtl_ni_tx_restart(ni);
}

static int rtl_ni_poll(struct napi_struct *napi, int budget)
{
	struct rtl_ni_rxq *rxq = container_of(napi, struct rtl_ni_rxq, napi);
	struct rtl9617c_ni *ni = rxq->ni;
	unsigned long flags;
	int done;

	if (rxq->id < ni->dma.num_rings) {
		struct rtl_ni_dma_ring *ring = &ni->dma.rings[rxq->id];

		if (READ_ONCE(ring->stopped) || READ_ONCE(ring->zc_skbs)) {
			spin_lock_irqsave(&ring->lock, flags);
			rtl_ni_dma_ring_reclaim(&ni->dma, ring);
			if (ring->stopped &&
			    rtl_ni_dma_ring_avail(ring, 1) &&
			    rtl_ni_dma_ring_tso_avail(ring))
				rtl_ni_wake_ring(ni, ring);
			spin_unlock_irqrestore(&ring->lock, flags);
		}
	}

	done = rtl_ni_qm_poll(rxq, budget);
	if (done < budget && napi_complete_done(napi, done)) {
		spin_lock_irqsave(&ni->rx_lock, flags);
		if (ni->rx_active)
			rtl_ni_irq_enable(ni, rxq->id, true);
		spin_unlock_irqrestore(&ni->rx_lock, flags);
	}
	if (READ_ONCE(rxq->refill.pending))
		rtl_ni_kick_timer(ni);
	return done;
}

static irqreturn_t rtl_ni_irq(int irq, void *data)
{
	struct rtl_ni_rxq *rxq = data;
	struct rtl9617c_ni *ni = rxq->ni;

	spin_lock(&ni->rx_lock);
	rtl_ni_irq_enable(ni, rxq->id, false);
	spin_unlock(&ni->rx_lock);
	napi_schedule_irqoff(&rxq->napi);
	return IRQ_HANDLED;
}

void rtl_ni_set_mac(struct rtl9617c_ni *ni)
{
	rtl_ni_write(ni, RTL_NI_GLB_MAC_ADDR_CFG0, get_unaligned_be32(ni->mac));
	rtl_ni_rmw(ni, RTL_NI_GLB_MAC_ADDR_CFG1, RTL_NI_GLB_MAC_ADDR1_MASK,
		   ni->mac[4]);
}

static void rtl_ni_l2te_fc_enable(struct rtl9617c_ni *ni, bool enable)
{
	if (enable) {
		rtl_ni_write(ni, RTL_L2TE_CB_GLB_THRSH,
			     FIELD_PREP(RTL_L2TE_CB_GLB_THRSH_HTH,
					L2TE_CB_GLB_HTH_BUFS) |
			     FIELD_PREP(RTL_L2TE_CB_GLB_THRSH_LTH,
					L2TE_CB_GLB_LTH_BUFS));
		rtl_ni_rmw(ni, RTL_L2TE_FC_GLB_TIMER, 0,
			   RTL_L2TE_FC_GLB_TIMER_EN);
		return;
	}

	rtl_ni_rmw(ni, RTL_L2TE_FC_GLB_TIMER, RTL_L2TE_FC_GLB_TIMER_EN, 0);
}

static int rtl_ni_engine_start(struct rtl9617c_ni *ni)
{
	unsigned long flags;
	unsigned int id;
	u32 cfg;
	int ret;

	rtl_ni_serdes_bringup(ni);

	rtl_ni_write(ni, RTL_L2TM_QM_EQ_CFG, L2TM_QM_EQ_INIT);
	rtl_ni_rmw(ni, RTL_L2TM_QM_PORT_PRVT_PROFILE(0),
		   RTL_L2TM_QM_PRVT_CNT_EVEN,
		   FIELD_PREP(RTL_L2TM_QM_PRVT_CNT_EVEN, L2TM_QM_PRVT_DEFAULT));
	rtl_ni_write(ni, RTL_L2TM_QM_GLOB_BUF_CFG, L2TM_QM_GLOB_BUF_INIT);
	rtl_ni_rmw(ni, RTL_L2TM_ES_SCH_CFG0(L2TM_ES_CPU_PORT),
		   RTL_L2TM_ES_SCH_VOQ_EN, RTL_L2TM_ES_SCH_VOQ_EN);
	rtl_ni_rmw(ni, RTL_L2TM_ES_CTRL,
		   RTL_L2TM_ES_CTRL_TX_EN | RTL_L2TM_ES_CTRL_CPU,
		   RTL_L2TM_ES_CTRL_TX_EN | RTL_L2TM_ES_CTRL_CPU);
	for (id = 0; id < RTL_NI_PORTS; id++) {
		if (!ni->ports[id])
			continue;
		if (rtl_ni_is_ge(id))
			rtl_ni_rmw(ni, RTL_L2TM_ES_CTRL,
				   RTL_L2TM_ES_CTRL_TX_EN | BIT(id),
				   RTL_L2TM_ES_CTRL_TX_EN | BIT(id));
		rtl_ni_rmw(ni, RTL_L2TM_ES_SCH_CFG0(id),
			   RTL_L2TM_ES_SCH_VOQ_EN, RTL_L2TM_ES_SCH_VOQ_EN);
	}

	ret = rtl_ni_dma_start(&ni->dma);
	if (ret)
		return ret;
	ret = rtl_ni_qm_start(ni);
	if (ret) {
		rtl_ni_dma_stop(&ni->dma);
		return ret;
	}

	for (id = 0; id < RTL_NI_GE_PORTS; id++)
		if (ni->ports[id])
			rtl_ni_rmw(ni, RTL_NI_PORT_RX_CTRL(id),
				   PORT_RX_CTRL_MASK, PORT_RX_CTRL_CPU);
	/*
	 * Program NI global/XGE6 packet length limits above 1518/1522 so
	 * bootloader defaults cannot truncate Baby Jumbo (1536+ MTU) frames.
	 */
	if (ni->ports[RTL_NI_PORT_P6]) {
		ni->xge_bypass = rtl_ni_read(ni, RTL_NI_XGE_BYPASS_CFG);
		ni->xge_bypass_saved = true;
		rtl_ni_rmw(ni, RTL_NI_XGE_BYPASS_CFG, RTL_NI_XGE_BYPASS_FIELDS,
			   RTL_NI_XGE_BYPASS_CPU0);
		rtl_ni_rmw(ni, RTL_NI_XGE_MAC_FRAME_LEN_MAX,
			   RTL_NI_XGE_MAX_FRAME_LEN_MASK, RTL_NI_QM_BUF_SIZE);
	}

	rtl_ni_rmw(ni, RTL_NI_GLB_STATIC, RTL_NI_GLB_PORT_TO_CPU, GLB_PORT_TO_CPU_DMA);
	rtl_ni_rmw(ni, RTL_L2TM_ES_CTRL,
		   RTL_L2TM_ES_CTRL_PORTS | RTL_L2TM_ES_CTRL_TX_EN,
		   RTL_L2TM_ES_CTRL_PORTS | RTL_L2TM_ES_CTRL_TX_EN);
	rtl_ni_l2te_fc_enable(ni, true);
	rtl_ni_fc_ext_init(ni);

	rtl_ni_set_mac(ni);
	rtl_ni_rmw(ni, RTL_NI_GLB_PKT_LEN_CFG,
		   RTL_NI_GLB_MIN_PKT_LEN | RTL_NI_GLB_MAX_PKT_LEN,
		   FIELD_PREP(RTL_NI_GLB_MIN_PKT_LEN, RTL_NI_PKT_MIN_BYTES) |
		   FIELD_PREP(RTL_NI_GLB_MAX_PKT_LEN, RTL_NI_QM_BUF_SIZE));
	mdelay(1);
	rtl_ni_rmw(ni, RTL_NI_GLB_SF_PKT_LEN_CFG, RTL_NI_GLB_MAX_PKT_LEN,
		   FIELD_PREP(RTL_NI_GLB_MAX_PKT_LEN, RTL_NI_QM_BUF_SIZE));
	mdelay(1);
	rtl_ni_write(ni, RTL_NI_RX_ADDR, (RTL_NI_XRAM_RX_END - 1) << 16);
	rtl_ni_write(ni, RTL_NI_TX_ADDR, (RTL_NI_XRAM_TX_END - 1) << 16 |
		     RTL_NI_XRAM_TX_START);
	cfg = rtl_ni_read(ni, RTL_NI_XRAM_CFG) & ~RTL_NI_XRAM_RX_PROMISC;
	rtl_ni_write(ni, RTL_NI_XRAM_CFG, cfg | RTL_NI_XRAM_CPU_DISABLE);
	usleep_range(100, 200);
	rtl_ni_write(ni, RTL_NI_XRAM_CFG, cfg | RTL_NI_XRAM_CPU_DISABLE);

	spin_lock_irqsave(&ni->timer_lock, flags);
	WRITE_ONCE(ni->tx_closing, false);
	WRITE_ONCE(ni->timer_armed, false);
	spin_unlock_irqrestore(&ni->timer_lock, flags);

	atomic_set(&ni->pon_stopped_mask, 0);
	for (id = 0; id < ni->dma.num_rings; id++)
		ni->dma.rings[id].stopped = false;
	for (id = 0; id < ni->qm.num_rxq; id++)
		napi_enable(&ni->qm.rxq[id].napi);

	spin_lock_irqsave(&ni->rx_lock, flags);
	ni->rx_active = true;
	for (id = 0; id < ni->qm.num_rxq; id++)
		rtl_ni_irq_enable(ni, id, true);
	spin_unlock_irqrestore(&ni->rx_lock, flags);
	rtl_fe_start(ni->fe);
	return 0;
}

static void rtl_ni_engine_stop(struct rtl9617c_ni *ni)
{
	unsigned long flags;
	unsigned int c;

	rtl_fe_stop(ni->fe);
	rtl_ni_l2te_fc_enable(ni, false);

	spin_lock_irqsave(&ni->timer_lock, flags);
	WRITE_ONCE(ni->tx_closing, true);
	WRITE_ONCE(ni->timer_armed, false);
	spin_unlock_irqrestore(&ni->timer_lock, flags);
	hrtimer_cancel(&ni->timer);

	if (ni->xge_bypass_saved) {
		rtl_ni_rmw(ni, RTL_NI_XGE_BYPASS_CFG, RTL_NI_XGE_BYPASS_FIELDS,
			   ni->xge_bypass & RTL_NI_XGE_BYPASS_FIELDS);
		ni->xge_bypass_saved = false;
	}

	spin_lock_irqsave(&ni->rx_lock, flags);
	ni->rx_active = false;
	for (c = 0; c < ni->qm.num_rxq; c++)
		rtl_ni_irq_enable(ni, c, false);
	spin_unlock_irqrestore(&ni->rx_lock, flags);

	rtl_ni_qm_stop(ni);

	for (c = 0; c < ni->qm.num_rxq; c++)
		synchronize_irq(ni->qm.rxq[c].irq);
	/* Allow in-flight L3QM DMA bursts to settle before disabling NAPI and
	 * releasing RX page_pool buffers back to the allocator.
	 */
	usleep_range(1000, 2000);
	for (c = 0; c < ni->qm.num_rxq; c++)
		napi_disable(&ni->qm.rxq[c].napi);
	hrtimer_cancel(&ni->timer);

	rtl_ni_qm_drain_slots(ni);

	rtl_ni_tx_rings_lock(ni, &flags);
	rtl_ni_dma_stop(&ni->dma);
	rtl_ni_tx_rings_unlock(ni, flags);
	rtl_ni_rmw(ni, RTL_NI_XRAM_CFG, RTL_NI_XRAM_CPU_DISABLE,
		   RTL_NI_XRAM_CPU_DISABLE);
}

int rtl_ni_engine_get(struct rtl9617c_ni *ni)
{
	bool started = false;
	int ret = 0;

	mutex_lock(&ni->lock);
	if (!ni->engine_started) {
		ret = rtl_ni_engine_start(ni);
		if (!ret) {
			ni->engine_started = true;
			started = true;
		}
	}
	if (!ret)
		ni->users++;
	mutex_unlock(&ni->lock);
	if (started)
		rtl_ni_notify_dma_reset();
	return ret;
}

void rtl_ni_engine_put(struct rtl9617c_ni *ni)
{
	mutex_lock(&ni->lock);
	if (!WARN_ON_ONCE(!ni->users))
		ni->users--;
	/*
	 * Keep the shared NI/L3QM/DMA/FE dataplane initialized across runtime
	 * port bounces (e.g. /etc/init.d/network restart).  Pulsing TAURUS
	 * QM_RESET_BIT at runtime after traffic has flowed wedges the NE AXI
	 * fabric and breaks active PE/WFO consumers; final teardown runs in
	 * rtl_ni_shutdown() / rtl_ni_remove().
	 */
	mutex_unlock(&ni->lock);
}

static int rtl_ni_base_mac(struct rtl9617c_ni *ni)
{
	int ret;

	ret = of_get_mac_address(ni->dev->of_node, ni->mac);
	if (ret == -EPROBE_DEFER)
		return ret;
	if (ret || !is_valid_ether_addr(ni->mac))
		eth_random_addr(ni->mac);
	return 0;
}

static void rtl_ni_napi_del(void *data)
{
	struct rtl9617c_ni *ni = data;
	unsigned int c;

	for (c = 0; c < ni->qm.num_rxq; c++) {
		if (!ni->qm.rxq[c].napi_added)
			continue;
		netif_napi_del(&ni->qm.rxq[c].napi);
		ni->qm.rxq[c].napi_added = false;
	}
	free_netdev(ni->napi_dev);
}

static void rtl_ni_qm_release(void *data)
{
	rtl_ni_qm_free(data);
}

static void rtl_ni_irq_affinity_clear(void *data)
{
	struct rtl_ni_rxq *rxq = data;

	irq_update_affinity_hint(rxq->irq, NULL);
}

static void rtl_ni_hostpol_sync(void *data)
{
	rtl_fe_hostpol_sync(data);
}

static int rtl_ni_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	unsigned int want_rxq = rtl_ni_rx_queues_get();
	unsigned int c, irq_cnt;
	struct rtl9617c_ni *ni;
	void __iomem *base;
	int ret;

	dev_info(dev, "enter rtl_ni_probe\n");

	ni = devm_kzalloc(dev, sizeof(*ni), GFP_KERNEL);
	if (!ni) {
		dev_err(dev, "devm_kzalloc failed\n");
		return -ENOMEM;
	}
	ni->dev = dev;
	spin_lock_init(&ni->timer_lock);
	spin_lock_init(&ni->tx_lock);
	spin_lock_init(&ni->rx_lock);
	ret = devm_mutex_init(dev, &ni->lock);
	if (ret) {
		dev_err(dev, "devm_mutex_init(lock) failed: %d\n", ret);
		return ret;
	}
	ret = devm_mutex_init(dev, &ni->wifi_reset_lock);
	if (ret) {
		dev_err(dev, "devm_mutex_init(wifi_reset_lock) failed: %d\n",
			ret);
		return ret;
	}
	ret = devm_mutex_init(dev, &ni->mib_lock);
	if (ret) {
		dev_err(dev, "devm_mutex_init(mib_lock) failed: %d\n", ret);
		return ret;
	}
	atomic_set(&ni->pon_stopped_mask, 0);
	atomic_long_set(&ni->rx_errors, 0);
	atomic_long_set(&ni->rx_dropped, 0);
	atomic_long_set(&ni->rx_zerocopy_pkts, 0);
	atomic_long_set(&ni->rx_copybreak_pkts, 0);
	atomic_long_set(&ni->rx_alloc_fallback, 0);
	atomic_long_set(&ni->rx_drop_alloc, 0);
	atomic_long_set(&ni->rx_drop_wifi, 0);
	atomic_long_set(&ni->rx_drop_source, 0);
	atomic_long_set(&ni->rx_drop_lan, 0);
	atomic_long_set(&ni->tx_sg_pkts, 0);
	atomic_long_set(&ni->tx_tso_pkts, 0);
	atomic_long_set(&ni->tx_bounce_pkts, 0);

	base = devm_platform_ioremap_resource_byname(pdev, "ni");
	if (IS_ERR(base)) {
		dev_err(dev, "ioremap ni failed: %ld\n", PTR_ERR(base));
		return PTR_ERR(base);
	}
	ni->base = base;
	ni->regs = devm_regmap_init_mmio(dev, base, &rtl_ni_regmap_config);
	if (IS_ERR(ni->regs)) {
		dev_err(dev, "regmap_init_mmio failed: %ld\n",
			PTR_ERR(ni->regs));
		return PTR_ERR(ni->regs);
	}
	ni->dma.base = devm_platform_ioremap_resource_byname(pdev, "dma");
	if (IS_ERR(ni->dma.base)) {
		dev_err(dev, "ioremap dma failed: %ld\n",
			PTR_ERR(ni->dma.base));
		return PTR_ERR(ni->dma.base);
	}
	{
		struct resource *dma_axi_res;

		dma_axi_res = platform_get_resource_byname(pdev, IORESOURCE_MEM,
							   "dma-axi");
		if (dma_axi_res) {
			ni->dma.axi = devm_ioremap_resource(dev, dma_axi_res);
			if (IS_ERR(ni->dma.axi)) {
				dev_err(dev, "ioremap dma-axi failed: %ld\n",
					PTR_ERR(ni->dma.axi));
				return PTR_ERR(ni->dma.axi);
			}
		} else {
			dev_warn(dev, "DT omits dma-axi; DMA_LSO AXI reorder not initialized\n");
		}
	}
	ni->qm.axi = devm_platform_ioremap_resource_byname(pdev, "qm-axi");
	if (IS_ERR(ni->qm.axi)) {
		dev_err(dev, "ioremap qm-axi failed: %ld\n",
			PTR_ERR(ni->qm.axi));
		return PTR_ERR(ni->qm.axi);
	}
	{
		struct resource *rst_res;

		rst_res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "reset");
		if (!rst_res)
			return -EINVAL;
		if (((rst_res->start >> 32) == 0 || (rst_res->start >> 32) == 4) &&
		    (rst_res->start & 0xffffffffULL) >= RTL_GLOBAL_BASE_PHYS &&
		    (rst_res->start & 0xffffffffULL) < RTL_GLOBAL_BASE_PHYS + 0x1000ULL) {
			struct regmap *glb;

			glb = syscon_regmap_lookup_by_compatible("realtek,taurus-soc");
			if (!IS_ERR(glb)) {
				ni->glb = glb;
				ni->reset_off = (u32)((rst_res->start & 0xffffffffULL) -
						      RTL_GLOBAL_BASE_PHYS);
			}
		}
		if (!ni->glb) {
			ni->reset = devm_platform_ioremap_resource_byname(pdev, "reset");
			if (IS_ERR(ni->reset)) {
				dev_err(dev, "ioremap reset failed: %ld\n",
					PTR_ERR(ni->reset));
				return PTR_ERR(ni->reset);
			}
		}
	}
	if (IS_ENABLED(CONFIG_RTL9617C_FE)) {
		ni->fe_axi = devm_platform_ioremap_resource_byname(pdev, "fe-axi");
		if (IS_ERR(ni->fe_axi)) {
			dev_err(dev, "ioremap fe-axi failed: %ld\n",
				PTR_ERR(ni->fe_axi));
			return PTR_ERR(ni->fe_axi);
		}
	}

	ni->qm.rxq[0].irq = platform_get_irq(pdev, 0);
	if (ni->qm.rxq[0].irq < 0) {
		dev_err(dev, "platform_get_irq failed: %d\n", ni->qm.rxq[0].irq);
		return ni->qm.rxq[0].irq;
	}
	irq_cnt = 1;
	for (c = 1; c < want_rxq; c++) {
		int irq = platform_get_irq_optional(pdev, c);

		if (irq <= 0)
			break;
		ni->qm.rxq[c].irq = irq;
		irq_cnt++;
	}
	ni->qm.num_rxq = irq_cnt;

	ret = rtl_ni_base_mac(ni);
	if (ret)
		return dev_err_probe(dev, ret, "rtl_ni_base_mac failed\n");

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret) {
		dev_err(dev, "dma_set_mask_and_coherent failed: %d\n", ret);
		return ret;
	}
	ret = rtl_ni_dma_alloc(ni);
	if (ret) {
		dev_err(dev, "rtl_ni_dma_alloc failed: %d\n", ret);
		return ret;
	}

	ni->napi_dev = alloc_netdev_dummy(0);
	if (!ni->napi_dev) {
		dev_err(dev, "alloc_netdev_dummy failed\n");
		return -ENOMEM;
	}
	ni->napi_dev->gro_flush_timeout = 100000;
	ni->napi_dev->napi_defer_hard_irqs = 2;
	for (c = 0; c < ni->qm.num_rxq; c++) {
		struct rtl_ni_rxq *rxq = &ni->qm.rxq[c];

		rxq->ni = ni;
		rxq->id = c;
		netif_napi_add(ni->napi_dev, &rxq->napi, rtl_ni_poll);
		rxq->napi_added = true;
	}
	ret = devm_add_action_or_reset(dev, rtl_ni_napi_del, ni);
	if (ret) {
		dev_err(dev, "devm_add_action(napi_del) failed: %d\n", ret);
		return ret;
	}

	ret = rtl_ni_qm_alloc(ni);
	if (ret) {
		dev_err(dev, "rtl_ni_qm_alloc failed: %d\n", ret);
		return ret;
	}
	ret = devm_add_action_or_reset(dev, rtl_ni_qm_release, ni);
	if (ret) {
		dev_err(dev, "devm_add_action(qm_release) failed: %d\n", ret);
		return ret;
	}
	hrtimer_setup(&ni->timer, rtl_ni_timer, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL_SOFT);
	INIT_WORK(&ni->tx_timeout_work, rtl_ni_tx_timeout_work_fn);

	rtl_ni_write(ni, RTL_QM_EPP64_P3_0_INT_EN, 0);
	rtl_ni_write(ni, RTL_QM_EPP64_P7_4_INT_EN, 0);
	for (c = 0; c < ni->qm.num_rxq; c++) {
		struct rtl_ni_rxq *rxq = &ni->qm.rxq[c];

		snprintf(rxq->irq_name, sizeof(rxq->irq_name), "%s-rx%u",
			 KBUILD_MODNAME, c);
		ret = devm_request_irq(dev, rxq->irq, rtl_ni_irq, 0,
				       rxq->irq_name, rxq);
		if (ret) {
			dev_err(dev, "devm_request_irq(%d) failed: %d\n",
				rxq->irq, ret);
			return ret;
		}
		if (ni->qm.num_rxq > 1 && c < nr_cpu_ids && cpu_possible(c)) {
			irq_set_affinity_and_hint(rxq->irq, cpumask_of(c));
			ret = devm_add_action_or_reset(dev,
						       rtl_ni_irq_affinity_clear,
						       rxq);
			if (ret)
				return ret;
		}
	}

	ret = rtl_te_flow_init(ni);
	if (ret)
		dev_warn(dev, "rtl_te_flow_init failed: %d\n", ret);

	ni->fe = rtl_fe_create(dev, ni->regs, ni->fe_axi,
			       ni->qm.lan_dq_bufs > 0, &ni->te);
	if (IS_ERR(ni->fe)) {
		dev_err(dev, "rtl_fe_create failed: %ld\n", PTR_ERR(ni->fe));
		rtl_te_flow_exit(ni);
		return PTR_ERR(ni->fe);
	}
	if (ni->fe)
		rtl_te_flow_set_sync(&ni->te, rtl_ni_hostpol_sync, ni->fe);

	rtl_ni_ptp_init_dev(ni, dev);

	platform_set_drvdata(pdev, ni);
	ret = rtl_ni_ports_register(ni);
	if (ret) {
		dev_err_probe(dev, ret, "rtl_ni_ports_register failed\n");
		rtl_ni_ptp_cleanup();
		rtl_te_flow_debugfs_exit(&ni->te);
		rtl_te_flow_set_sync(&ni->te, NULL, NULL);
		rtl_fe_destroy(ni->fe);
		rtl_te_flow_exit(ni);
		return ret;
	}

	rtl_ni_mib_init(ni);
	rtl_ni_qm_register_ni(ni);
	if (IS_REACHABLE(CONFIG_RTL9617C_WIFI)) {
		ret = rtl_wifi_start(dev);
		if (ret)
			dev_warn(dev, "NI Wi-Fi notifier unavailable: %d\n", ret);
	}

	dev_info(dev, "rtl_ni_probe succeeded (rxq=%u, txq=%u)\n",
		 ni->qm.num_rxq, ni->dma.num_rings);
	return 0;
}

static void rtl_ni_shutdown(struct platform_device *pdev)
{
	struct rtl9617c_ni *ni = platform_get_drvdata(pdev);
	unsigned int id;

	if (!ni)
		return;

	if (IS_REACHABLE(CONFIG_RTL9617C_WIFI))
		rtl_wifi_stop();
	rtl_ni_qm_unregister_ni(ni);
	rtl_ni_mib_exit(ni);
	cancel_work_sync(&ni->tx_timeout_work);

	rtnl_lock();
	for (id = 0; id < RTL_NI_PORTS; id++) {
		struct rtl9617c_ni_port *port = ni->ports[id];

		if (port && port->registered && netif_running(port->dev))
			dev_close(port->dev);
	}
	rtnl_unlock();

	rtl_ni_l2fe_unregister_ni();
	cancel_work_sync(&ni->tx_timeout_work);
	mutex_lock(&ni->lock);
	if (ni->engine_started) {
		rtl_ni_engine_stop(ni);
		ni->engine_started = false;
		ni->users = 0;
	}
	mutex_unlock(&ni->lock);
	WRITE_ONCE(ni->tx_closing, true);
	hrtimer_cancel(&ni->timer);
}

static void rtl_ni_remove(struct platform_device *pdev)
{
	struct rtl9617c_ni *ni = platform_get_drvdata(pdev);

	if (IS_REACHABLE(CONFIG_RTL9617C_WIFI))
		rtl_wifi_stop();
	rtl_ni_qm_unregister_ni(ni);
	rtl_ni_mib_exit(ni);
	rtl_ni_ports_unregister(ni);
	rtl_ni_ptp_cleanup();
	rtl_ni_l2fe_unregister_ni();
	cancel_work_sync(&ni->tx_timeout_work);
	mutex_lock(&ni->lock);
	if (ni->engine_started) {
		rtl_ni_engine_stop(ni);
		ni->engine_started = false;
		ni->users = 0;
	}
	mutex_unlock(&ni->lock);
	rtl_te_flow_debugfs_exit(&ni->te);
	rtl_te_flow_set_sync(&ni->te, NULL, NULL);
	rtl_fe_destroy(ni->fe);
	WRITE_ONCE(ni->tx_closing, true);
	hrtimer_cancel(&ni->timer);
	rtl_te_flow_exit(ni);
}

static const struct of_device_id rtl_ni_of_match[] = {
	{ .compatible = "realtek,rtl9617c-ni" },
	{ }
};
MODULE_DEVICE_TABLE(of, rtl_ni_of_match);

static struct platform_driver rtl_ni_driver = {
	.probe = rtl_ni_probe,
	.remove = rtl_ni_remove,
	.shutdown = rtl_ni_shutdown,
	.driver = {
		.name = "rtl9617c-ni",
		.of_match_table = rtl_ni_of_match,
	},
};
module_platform_driver(rtl_ni_driver);

MODULE_DESCRIPTION("Realtek RTL9617C network interface driver");
MODULE_LICENSE("GPL");
