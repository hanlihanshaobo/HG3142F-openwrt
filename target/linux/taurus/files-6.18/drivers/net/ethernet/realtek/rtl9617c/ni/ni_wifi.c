// SPDX-License-Identifier: GPL-2.0-or-later
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/export.h>
#include <linux/rcupdate.h>
#include <linux/rtnetlink.h>
#include <net/gro.h>

#include "ni.h"
#include "fe/fe_priv.h"
#include "rtl9617c-wifi-format.h"

#define RTL_WIFI_UPLINK_DMA_BYTES	(RTL_NI_WIFI_UPLINK_ENTRIES * \
					 sizeof(struct rtl_ni_dma_desc))
#define RTL_WIFI_UPLINK_ORDER		10

int rtl9617c_ni_wifi_attach(struct device *dev,
			    struct rtl9617c_ni_wifi_endpoint *endpoint)
{
	struct rtl9617c_ni *ni = dev_get_drvdata(dev);
	unsigned int id;
	int ret;

	ASSERT_RTNL();
	if (!ni->fe)
		return -EOPNOTSUPP;
	for (id = 1; id <= RTL_NI_WIFI_IDS; id++)
		if (!rcu_access_pointer(ni->wifi[id]))
			break;
	if (id > RTL_NI_WIFI_IDS)
		return -ENOSPC;
	ret = rtl_ni_engine_get(ni);
	if (ret)
		return ret;
	ret = rtl_fe_add_wifi_port(ni->fe, endpoint->netdev, id);
	if (ret) {
		rtl_ni_engine_put(ni);
		return ret;
	}
	dev_hold(endpoint->netdev);
	rcu_assign_pointer(ni->wifi[id], endpoint);
	return id;
}
EXPORT_SYMBOL_GPL(rtl9617c_ni_wifi_attach);

int rtl9617c_ni_wifi_detach(struct device *dev, unsigned int id)
{
	struct rtl9617c_ni *ni = dev_get_drvdata(dev);
	struct rtl9617c_ni_wifi_endpoint *endpoint;
	unsigned int c;
	int ret;

	ASSERT_RTNL();
	if (!id || id > RTL_NI_WIFI_IDS)
		return -EINVAL;
	endpoint = rcu_access_pointer(ni->wifi[id]);
	if (!endpoint)
		return -ENODEV;

	rtl_fe_flush_port(ni->fe, endpoint->netdev);
	ret = rtl_ni_dma_vp_drain_wait(&ni->dma);
	if (ret)
		dev_warn(ni->dev, "Wi-Fi VP drain timed out: %d\n", ret);
	usleep_range(1000, 2000);

	for (c = 0; c < ni->qm.num_rxq; c++) {
		struct rtl_ni_rxq *rxq = &ni->qm.rxq[c];

		napi_disable(&rxq->napi);
		local_bh_disable();
		rtl_ni_qm_poll(rxq, 1024);
		napi_gro_flush(&rxq->napi, false);
		netif_receive_skb_list(&rxq->napi.gro.rx_list);
		rxq->napi.gro.rx_count = 0;
		local_bh_enable();
	}
	rcu_assign_pointer(ni->wifi[id], NULL);
	for (c = 0; c < ni->qm.num_rxq; c++) {
		struct rtl_ni_rxq *rxq = &ni->qm.rxq[c];

		napi_enable(&rxq->napi);
		napi_schedule(&rxq->napi);
	}
	synchronize_net();
	dev_put(endpoint->netdev);
	rtl_ni_engine_put(ni);
	return 0;
}
EXPORT_SYMBOL_GPL(rtl9617c_ni_wifi_detach);

int rtl9617c_ni_wifi_id(struct device *dev, struct net_device *netdev)
{
	struct rtl9617c_ni *ni = dev_get_drvdata(dev);
	unsigned int id;
	int ret = -ENODEV;

	rcu_read_lock();
	for (id = 1; id <= RTL_NI_WIFI_IDS; id++) {
		struct rtl9617c_ni_wifi_endpoint *endpoint =
			rcu_dereference(ni->wifi[id]);

		if (endpoint && endpoint->netdev == netdev) {
			ret = id;
			break;
		}
	}
	rcu_read_unlock();
	return ret;
}
EXPORT_SYMBOL_GPL(rtl9617c_ni_wifi_id);

bool rtl9617c_ni_wifi_enabled(struct device *dev)
{
	struct rtl9617c_ni *ni = dev_get_drvdata(dev);

	return ni->fe && rtl_fe_is_enabled(ni->fe);
}
EXPORT_SYMBOL_GPL(rtl9617c_ni_wifi_enabled);

int rtl9617c_ni_wifi_peer_route(struct device *dev, struct net_device *netdev,
				const u8 *address, unsigned int destination)
{
	struct rtl9617c_ni *ni = dev_get_drvdata(dev);

	return rtl_fe_wifi_peer_route(ni->fe, netdev, address, destination);
}
EXPORT_SYMBOL_GPL(rtl9617c_ni_wifi_peer_route);

int rtl9617c_ni_wifi_lookup(struct device *dev, struct sk_buff *skb,
			    unsigned int id)
{
	struct rtl9617c_ni *ni = dev_get_drvdata(dev);

	return rtl_ni_dma_wifi_xmit(&ni->dma, skb, id);
}
EXPORT_SYMBOL_GPL(rtl9617c_ni_wifi_lookup);

int rtl9617c_ni_wifi_radio_attach(struct device *dev, unsigned int slot,
				  struct rtl9617c_wifi_radio_info *info)
{
	struct rtl9617c_ni *ni = dev_get_drvdata(dev);
	struct rtl_ni_wifi_radio *radio;
	void *uplink;
	dma_addr_t uplink_dma;
	unsigned int vp;
	int ret;

	if (slot >= RTL_NI_WIFI_RADIOS)
		return -EINVAL;
	memset(info, 0, sizeof(*info));

	ret = rtl_ni_engine_get(ni);
	if (ret)
		return ret;

	mutex_lock(&ni->lock);
	radio = &ni->wifi_radio[slot];
	if (radio->active) {
		ret = -EBUSY;
		goto err_unlock;
	}

	ret = rtl_ni_qm_wifi_radio_attach(ni, slot, info);
	if (ret)
		goto err_unlock;

	uplink = dma_alloc_coherent(ni->dev, RTL_WIFI_UPLINK_DMA_BYTES,
				    &uplink_dma, GFP_KERNEL);
	if (!uplink || upper_32_bits(uplink_dma + RTL_WIFI_UPLINK_DMA_BYTES - 1)) {
		if (uplink)
			dma_free_coherent(ni->dev, RTL_WIFI_UPLINK_DMA_BYTES,
					  uplink, uplink_dma);
		ret = -ENOMEM;
		goto err_qm;
	}
	memset(uplink, 0, RTL_WIFI_UPLINK_DMA_BYTES);

	vp = RTL_NI_WIFI_VP_FIRST + slot;
	ret = rtl_ni_dma_wifi_vp_start(&ni->dma, vp, uplink_dma,
				       RTL_WIFI_UPLINK_ORDER, &info->vp_regs);
	if (ret) {
		dma_free_coherent(ni->dev, RTL_WIFI_UPLINK_DMA_BYTES, uplink,
				  uplink_dma);
		goto err_qm;
	}

	radio->uplink = uplink;
	radio->uplink_dma = uplink_dma;
	radio->vp = vp;
	radio->active = true;

	info->vp = vp;
	info->uplink_dma = uplink_dma;
	info->vp_read = rtl_ni_dma_wifi_vp_reg_read(ni, vp) &
			(RTL_NI_WIFI_UPLINK_ENTRIES - 1);
	mutex_unlock(&ni->lock);
	return 0;

err_qm:
	rtl_ni_qm_wifi_radio_detach(ni, slot);
err_unlock:
	mutex_unlock(&ni->lock);
	rtl_ni_engine_put(ni);
	return ret;
}
EXPORT_SYMBOL_GPL(rtl9617c_ni_wifi_radio_attach);

void rtl9617c_ni_wifi_radio_detach(struct device *dev, unsigned int slot)
{
	struct rtl9617c_ni *ni = dev_get_drvdata(dev);
	struct rtl_ni_wifi_radio *radio;
	bool was_active = false;

	if (slot >= RTL_NI_WIFI_RADIOS)
		return;

	mutex_lock(&ni->lock);
	radio = &ni->wifi_radio[slot];
	if (radio->active) {
		rtl_ni_dma_wifi_vp_stop(&ni->dma, radio->vp);
		rtl_ni_qm_wifi_radio_detach(ni, slot);
		if (radio->uplink)
			dma_free_coherent(ni->dev, RTL_WIFI_UPLINK_DMA_BYTES,
					  radio->uplink, radio->uplink_dma);
		radio->uplink = NULL;
		radio->uplink_dma = 0;
		radio->vp = 0;
		radio->active = false;
		was_active = true;
	}
	mutex_unlock(&ni->lock);

	if (was_active)
		rtl_ni_engine_put(ni);
}
EXPORT_SYMBOL_GPL(rtl9617c_ni_wifi_radio_detach);

u32 rtl9617c_ni_wifi_vp_read(struct device *dev, unsigned int slot)
{
	struct rtl9617c_ni *ni = dev_get_drvdata(dev);
	struct rtl_ni_wifi_radio *radio;
	u32 val = 0;

	if (slot >= RTL_NI_WIFI_RADIOS)
		return 0;
	mutex_lock(&ni->lock);
	radio = &ni->wifi_radio[slot];
	if (radio->active)
		val = rtl_ni_dma_wifi_vp_reg_read(ni, radio->vp);
	mutex_unlock(&ni->lock);
	return val;
}
EXPORT_SYMBOL_GPL(rtl9617c_ni_wifi_vp_read);

int rtl9617c_ni_wifi_register_reset(struct device *dev, unsigned int slot,
				    const struct rtl9617c_ni_dma_reset_ops *ops,
				    void *ctx)
{
	struct rtl9617c_ni *ni = dev_get_drvdata(dev);

	if (!ni || slot >= RTL_NI_WIFI_RADIOS || !ops)
		return -EINVAL;
	mutex_lock(&ni->wifi_reset_lock);
	ni->wifi_radio[slot].reset_ops = ops;
	ni->wifi_radio[slot].reset_ctx = ctx;
	mutex_unlock(&ni->wifi_reset_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(rtl9617c_ni_wifi_register_reset);

void rtl9617c_ni_wifi_unregister_reset(struct device *dev, unsigned int slot)
{
	struct rtl9617c_ni *ni = dev_get_drvdata(dev);

	if (!ni || slot >= RTL_NI_WIFI_RADIOS)
		return;
	mutex_lock(&ni->wifi_reset_lock);
	ni->wifi_radio[slot].reset_ops = NULL;
	ni->wifi_radio[slot].reset_ctx = NULL;
	mutex_unlock(&ni->wifi_reset_lock);
}
EXPORT_SYMBOL_GPL(rtl9617c_ni_wifi_unregister_reset);

void rtl_ni_wifi_pre_dma_reset(struct rtl9617c_ni *ni)
{
	unsigned int slot;

	mutex_lock(&ni->wifi_reset_lock);
	for (slot = 0; slot < RTL_NI_WIFI_RADIOS; slot++) {
		const struct rtl9617c_ni_dma_reset_ops *ops =
			ni->wifi_radio[slot].reset_ops;

		if (ops && ops->pre_reset)
			ops->pre_reset(ni->wifi_radio[slot].reset_ctx);
	}
	mutex_unlock(&ni->wifi_reset_lock);
}

/* Caller holds ni->lock (and TX ring locks). */
void rtl_ni_wifi_rearm_vps(struct rtl9617c_ni *ni)
{
	unsigned int slot;

	for (slot = 0; slot < RTL_NI_WIFI_RADIOS; slot++) {
		struct rtl_ni_wifi_radio *radio = &ni->wifi_radio[slot];
		void __iomem *vp_regs;
		int ret;

		if (!radio->active || !radio->uplink)
			continue;
		memset(radio->uplink, 0, RTL_WIFI_UPLINK_DMA_BYTES);
		dma_wmb();
		ret = rtl_ni_dma_wifi_vp_start(&ni->dma, radio->vp,
					       radio->uplink_dma,
					       RTL_WIFI_UPLINK_ORDER, &vp_regs);
		if (ret)
			dev_err(ni->dev,
				"Wi-Fi radio%u VP%u re-arm failed: %d\n",
				slot, radio->vp, ret);
	}
}

void rtl_ni_wifi_post_dma_reset(struct rtl9617c_ni *ni)
{
	unsigned int slot;

	mutex_lock(&ni->wifi_reset_lock);
	for (slot = 0; slot < RTL_NI_WIFI_RADIOS; slot++) {
		const struct rtl9617c_ni_dma_reset_ops *ops =
			ni->wifi_radio[slot].reset_ops;

		if (ops && ops->post_reset)
			ops->post_reset(ni->wifi_radio[slot].reset_ctx);
	}
	mutex_unlock(&ni->wifi_reset_lock);
}
