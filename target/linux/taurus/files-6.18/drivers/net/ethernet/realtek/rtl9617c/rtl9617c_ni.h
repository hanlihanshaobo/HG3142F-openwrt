/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef RTL9617C_NI_H
#define RTL9617C_NI_H

#include <linux/device.h>
#include <linux/netdevice.h>

#define RTL9617C_NI_MIB_RX		26
#define RTL9617C_NI_MIB_TX		26
#define RTL9617C_NI_MIB_COUNTERS	(RTL9617C_NI_MIB_RX + RTL9617C_NI_MIB_TX)
#define RTL9617C_NI_TX_OFFLOAD_FEATURES	(NETIF_F_IP_CSUM | NETIF_F_IPV6_CSUM | \
					 NETIF_F_SG | NETIF_F_TSO | NETIF_F_TSO6)

struct rtl_itu_paths;

struct rtl9617c_ni_endpoint {
	struct net_device *netdev;
	void (*receive)(struct rtl9617c_ni_endpoint *endpoint,
			struct napi_struct *napi, struct sk_buff *skb,
			unsigned int source);
	void (*wake)(struct rtl9617c_ni_endpoint *endpoint);
	void (*update_features)(struct rtl9617c_ni_endpoint *endpoint);
};

struct rtl9617c_ni_frame {
	u32 header_high;
	u32 header_low;
	const u8 *prefix;
	unsigned int prefix_length;
	bool raw_payload;
	bool oam;
};

/*
 * Optional out-of-tree TX offload hook (e.g. PE coprocessor scheduler).
 * Scalar signature avoids struct-layout coupling across out-of-tree modules.
 * Return 0 when the hook consumes skb and takes ownership of hardware TX;
 * return negative to pass through to native NI DMA TX unchanged.
 */
typedef int (*rtl9617c_ni_tx_hook_t)(struct net_device *owner,
				     struct sk_buff *skb,
				     u32 header_high, u32 header_low,
				     const u8 *prefix,
				     unsigned int prefix_len,
				     bool oam);
typedef void (*rtl9617c_ni_dma_reset_cb_t)(void);

int rtl9617c_ni_register_tx_hook(rtl9617c_ni_tx_hook_t fn,
				 rtl9617c_ni_dma_reset_cb_t on_dma_reset);
void rtl9617c_ni_unregister_tx_hook(rtl9617c_ni_tx_hook_t fn);

/*
 * Direct L3QM CPU_EPP_FIFO RX ring setup for PE0 (core=0, CPU port 4, LDPID 0x14,
 * EQ3+EQ13) and PE1 (core=1, CPU port 5, LDPID 0x15, EQ14+EQ15).
 * rx_pool_dma must be 1 MiB (512 x 2 KiB) 32-bit coherent DMA; epp_ring_dma
 * must be 8 KiB (8 VoQs x 1024B) 32-bit coherent DMA.
 */
int rtl9617c_ni_pe_rx_setup(unsigned int core, dma_addr_t rx_pool_dma,
			    size_t rx_pool_size, dma_addr_t epp_ring_dma);
void rtl9617c_ni_pe_rx_teardown(unsigned int core);

int rtl9617c_ni_open(struct device *dev);
void rtl9617c_ni_close(struct device *dev, struct net_device *owner);
netdev_tx_t rtl9617c_ni_transmit(struct device *dev, struct net_device *owner,
				 struct sk_buff *skb,
				 const struct rtl9617c_ni_frame *frame);
int rtl9617c_ni_pon_attach(struct device *dev,
			   struct rtl9617c_ni_endpoint *endpoint);
void rtl9617c_ni_pon_detach(struct device *dev);
u32 rtl9617c_ni_pon_gate(struct device *dev, u32 enabled);
int rtl9617c_ni_report_configure(struct device *dev, unsigned int low,
				 unsigned int high);
u32 rtl9617c_ni_report_state(struct device *dev);
int rtl9617c_ni_oam_configure(struct device *dev);
int rtl9617c_ni_mib_read(struct device *dev, unsigned int port,
			 u64 counters[RTL9617C_NI_MIB_COUNTERS]);
int rtl9617c_ni_port_mib_stats64(struct device *dev, unsigned int port,
				 struct rtnl_link_stats64 *stats);

int rtl9617c_ni_fe_add_port(struct device *dev, struct net_device *netdev,
			    unsigned int llid);
void rtl9617c_ni_fe_remove_port(struct device *dev, struct net_device *netdev);
struct tc_ets_qopt_offload;

int rtl9617c_ni_ets_to_weights(const struct tc_ets_qopt_offload *qopt,
			       u8 weights[8]);
int rtl9617c_ni_pon_setup_tc(struct device *dev, enum tc_setup_type type,
			     void *data);
int rtl9617c_ni_fe_setup_tc(struct device *dev, struct net_device *netdev,
			    enum tc_setup_type type, void *data);
int rtl9617c_ni_fe_attach(struct device *dev);
int rtl9617c_ni_fe_detach(struct device *dev);
ssize_t rtl9617c_ni_fe_state(struct device *dev, char *buffer);
int rtl9617c_ni_itu_paths(struct device *dev, struct net_device *netdev,
			  const struct rtl_itu_paths *paths);
netdev_features_t rtl9617c_ni_tx_offload_features(void);
unsigned int rtl9617c_ni_tx_gso_max(void);

#endif
