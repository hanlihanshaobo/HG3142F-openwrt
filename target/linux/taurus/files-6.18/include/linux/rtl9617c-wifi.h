/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef RTL9617C_WIFI_H
#define RTL9617C_WIFI_H

#include <linux/device.h>
#include <linux/netdevice.h>

#define RTL9617C_WIFI_EPP_SHIFT		15
#define RTL9617C_WIFI_EPP_BYTES		(1U << RTL9617C_WIFI_EPP_SHIFT)
#define RTL9617C_WIFI_HAS_DMA_RESET	1

struct rtl9617c_ni_dma_reset_ops {
	void (*pre_reset)(void *ctx);
	void (*post_reset)(void *ctx);
};

struct rtl9617c_ni_wifi_endpoint {
	struct net_device *netdev;
	void (*receive)(struct rtl9617c_ni_wifi_endpoint *endpoint,
			struct napi_struct *napi, struct sk_buff *skb,
			bool forwarded);
};

struct rtl9617c_wifi_radio_info {
	unsigned int vp;
	void __iomem *vp_regs;
	dma_addr_t uplink_dma;
	unsigned int cpu;
	unsigned int eq;
	u32 epp_prod_reg;
	u32 epp_cons_reg;
	u32 epp_base_reg;
	u32 eq_push_reg;
	unsigned int epp_shift;
	u32 epp_base;
	u32 epp_cursor;
	u32 epp_cursors[8];
	u32 vp_read;
};

int rtl9617c_ni_wifi_attach(struct device *dev,
			    struct rtl9617c_ni_wifi_endpoint *endpoint);
int rtl9617c_ni_wifi_detach(struct device *dev, unsigned int id);
int rtl9617c_ni_wifi_id(struct device *dev, struct net_device *netdev);
bool rtl9617c_ni_wifi_enabled(struct device *dev);
int rtl9617c_ni_wifi_peer_route(struct device *dev, struct net_device *netdev,
				const u8 *address, unsigned int destination);
int rtl9617c_ni_wifi_lookup(struct device *dev, struct sk_buff *skb,
			    unsigned int id);
int rtl9617c_ni_wifi_radio_attach(struct device *dev, unsigned int slot,
				  struct rtl9617c_wifi_radio_info *info);
void rtl9617c_ni_wifi_radio_detach(struct device *dev, unsigned int slot);
u32 rtl9617c_ni_wifi_vp_read(struct device *dev, unsigned int slot);
int rtl9617c_ni_wifi_register_reset(struct device *dev, unsigned int slot,
				    const struct rtl9617c_ni_dma_reset_ops *ops,
				    void *ctx);
void rtl9617c_ni_wifi_unregister_reset(struct device *dev, unsigned int slot);

#if IS_ENABLED(CONFIG_RTL9617C_WIFI)
int rtl_wifi_start(struct device *ni);
void rtl_wifi_stop(void);
int rtl9617c_wifi_setup_tc(struct net_device *netdev, enum tc_setup_type type,
			   void *data);
int rtl9617c_wifi_peer_route(struct net_device *netdev, const u8 *address,
			     unsigned int destination);
int rtl9617c_wifi_id(struct net_device *netdev);
#else
static inline int rtl_wifi_start(struct device *ni) { return 0; }
static inline void rtl_wifi_stop(void) {}
static inline int rtl9617c_wifi_setup_tc(struct net_device *netdev,
					 enum tc_setup_type type, void *data)
{
	return -EOPNOTSUPP;
}
static inline int rtl9617c_wifi_peer_route(struct net_device *netdev,
					   const u8 *address,
					   unsigned int destination)
{
	return -EOPNOTSUPP;
}
static inline int rtl9617c_wifi_id(struct net_device *netdev)
{
	return -ENODEV;
}
#endif

#endif
