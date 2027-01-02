// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * HG3142F BCM6855 CFE2: single linked GPHY, U-Boot handoff only.
 * Hardware reference: Broadcom u-boot-2019.07/drivers/net/bcmbca/xrdp/
 * bcmbca_xrdp_api.c, rdd_data_structures.h (GEN45), rdp_drv_sbpm.c.
 * No DDR DMA pool, firmware upload, PHY reset or BBH reconfiguration.
 */
#include <linux/crc32.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/hrtimer.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_net.h>
#include <linux/platform_device.h>
#include <linux/workqueue.h>

#define CFE2_BASE 0x82000000
#define CFE2_SIZE 0x008ac000
#define CFE2_CRC 0x350fd58d
#define SRAM 0x700000
#define RNR 0x800000
#define SBPM 0x8a1000
#define MAC(p) (0x8a8000 + (p) * 0x1000)
#define MAC_IDLE 0x018000d8
#define MAC_LINK_1000_FULL 0x3a
#define NUM_MACS 4
#define RX(i) (SRAM + 0x800 + (i) * 16)
#define TX (SRAM + 0x50)
#define DEST (SRAM + 0xdc)
#define DONE(p) (SRAM + 0x180 + (p))
#define BUF 128
#define HEAD 18
#define NBUF 2048
#define MAX_FRAME 1522
#define TICK_NS 500000

struct hg {
	struct net_device *dev;
	void __iomem *io;
	struct napi_struct napi;
	struct hrtimer tick;
	struct delayed_work link_work;
	spinlock_t lock; /* SBPM has one command/reply channel for the CPU */
	u8 port, next, submitted;
	bool active, failed;
};

static int identify(struct hg *h)
{
	static const struct { u16 off; u32 value; } ctx[] = {
		{0, 0x4c}, {0x24, 0x04000000}, {0x28, 18}, {0x2c, 0},
		{0x40, 0x140}, {0x44, 0x800}, {0x80, 0xb4}, {0xa0, 0x50}, {0xa4, 0xdc}
	};
	void __iomem *io = h->io;
	u32 i, crc = ~0U;

	for (i = 0; i < ARRAY_SIZE(ctx); i++)
		if (ioread32be(io + SRAM + 0x18000 + ctx[i].off) != ctx[i].value)
			return -ENODEV;
	for (i = 0x10000; i < 0x18000; i += 4) {
		__le32 v = cpu_to_le32(readl(io + SRAM + i));

		crc = crc32_le(crc, (u8 *)&v, 4);
	}
	if ((crc ^ ~0U) != CFE2_CRC || readl(io + RNR) != 0x0101f301 ||
	    readl(io + RNR + 0x44) != 0x820 || readl(io + 0x880004) != 0x1fbf)
		return -ENODEV;
	for (i = 0; i < NUM_MACS; i++)
		if (readl(io + MAC(i) + 8) != MAC_IDLE)
			return -EBUSY;
	return 0;
}

/* Registers are little endian; all four SRAM descriptor words are big endian. */
static int sbpm(struct hg *h, u32 off, u32 request, u32 *reply)
{
	void __iomem *cmd = h->io + SBPM + off;
	u32 v = 0;
	int i;

	writel(request, cmd);
	for (i = 0; i < 1000; i++) {
		v = readl(cmd + 4);
		if (!(v & BIT(30)) && (off == 0x24 || (v & BIT(31)))) {
			if (!(v & 1))
				break;
			if (reply)
				*reply = v;
			return 0;
		}
		cpu_relax();
	}
	netdev_err(h->dev, "SBPM cmd=%x req=%08x reply=%08x\n", off, request, v);
	return -EIO;
}

/* Once a command times out ownership is ambiguous. Never retry a free. */
static void fault(struct hg *h)
{
	WRITE_ONCE(h->failed, true);
	h->active = false;
	writel(MAC_IDLE, h->io + MAC(h->port) + 8);
	netif_stop_queue(h->dev);
	netif_carrier_off(h->dev);
	netdev_err(h->dev, "datapath stopped at RX slot %u\n", h->next);
}

static int copy_rx(struct hg *h, unsigned int bn, u8 *out, int len)
{
	int skip = HEAD;

	while (len > 0) {
		int n = min(len, BUF - skip);
		u32 r;

		if (bn >= NBUF)
			return -ERANGE;
		memcpy_fromio(out, h->io + bn * BUF + skip, n);
		out += n;
		len -= n;
		skip = 0;
		if (!len)
			break;
		if (sbpm(h, 0x24, bn, &r) || (r & BIT(15)))
			return -EIO;
		bn = (r >> 1) & 0x3fff;
	}
	return 0;
}

static int rx_one(struct hg *h, struct sk_buff **result)
{
	void __iomem *pd = h->io + RX(h->next);
	struct sk_buff *skb = NULL;
	u32 a, b, c, bn, len;
	int i;

	b = ioread32be(pd + 4);
	if (!b) {
		/* A previous bootloader read or module reload can move the cursor. */
		for (i = 1; i < 64; i++) {
			u8 slot = (h->next + i) & 63;

			if (ioread32be(h->io + RX(slot) + 4)) {
				h->next = slot;
				pd = h->io + RX(slot);
				b = ioread32be(pd + 4);
				break;
			}
		}
		if (!b)
			return 0;
	}
	a = ioread32be(pd);
	c = ioread32be(pd + 8);
	if (b != ioread32be(pd + 4))
		return 0;
	bn = (a >> 14) & 0xffff;
	len = (b >> 2) & 0x3fff;
	if ((a & 0xc0000000) != BIT(31) || bn >= NBUF || (b & BIT(16)) ||
	    !(c & BIT(31)) || ((c >> 25) & 31) != h->port || (c & 0x1fc0)) {
		netdev_err(h->dev, "unexpected PD %08x %08x %08x\n", a, b, c);
		return -EINVAL;
	}
	if (len >= ETH_HLEN && len <= MAX_FRAME)
		skb = napi_alloc_skb(&h->napi, len);
	if (skb && copy_rx(h, bn, skb_put(skb, len), len)) {
		dev_kfree_skb_any(skb);
		return -EIO;
	}
	writel(0, pd + 12);
	writel(0, pd + 8);
	writel(0, pd);
	writel(0, pd + 4);
	h->next = (h->next + 1) & 63;
	if (sbpm(h, 0x38, BIT(31) | (18 << 14) | bn, NULL)) {
		dev_kfree_skb_any(skb);
		return -EIO;
	}
	*result = skb;
	return 1;
}

static bool tx_ready(struct hg *h)
{
	u8 pending = h->submitted - readb(h->io + DONE(h->port));

	return pending < 8 && !(ioread32be(h->io + TX + 4) & 0x3fff);
}

static int poll_rx(struct napi_struct *napi, int budget)
{
	struct hg *h = container_of(napi, struct hg, napi);
	struct net_device *lan = h->dev;
	int count;

	for (count = 0; count < budget; count++) {
		struct sk_buff *skb = NULL;
		int rc;

		spin_lock(&h->lock);
		if (h->active && netif_queue_stopped(lan) && tx_ready(h))
			netif_wake_queue(lan);
		rc = h->active ? rx_one(h, &skb) : 0;
		if (rc < 0) {
			DEV_STATS_INC(lan, rx_errors);
			fault(h);
		}
		spin_unlock(&h->lock);
		if (rc <= 0)
			break;
		if (!skb) {
			DEV_STATS_INC(lan, rx_dropped);
			continue;
		}
		dev_sw_netstats_rx_add(lan, skb->len);
		skb->protocol = eth_type_trans(skb, lan);
		napi_gro_receive(napi, skb);
	}
	if (count < budget)
		napi_complete_done(napi, count);
	return count;
}

static enum hrtimer_restart tick(struct hrtimer *t)
{
	struct hg *h = container_of(t, struct hg, tick);

	if (READ_ONCE(h->failed))
		return HRTIMER_NORESTART;
	napi_schedule(&h->napi);
	hrtimer_forward_now(t, ns_to_ktime(TICK_NS));
	return HRTIMER_RESTART;
}

static int send_frame(struct hg *h, const u8 *data, unsigned int len)
{
	void __iomem *pd = h->io + TX;
	u32 head = 0, tail = 0, count = 0, pos = 0;

	while (pos < len) {
		u32 reply, bn, n = min_t(u32, BUF, len - pos);

		if (sbpm(h, 4, 30 << 14, &reply))
			return -EIO;
		bn = (reply >> 1) & 0x3fff;
		if (bn >= NBUF)
			return -ERANGE;
		memcpy_toio(h->io + bn * BUF, data + pos, n);
		if (!count)
			head = bn;
		else if (sbpm(h, 0x1c, tail | BIT(14) | (bn << 16), NULL))
			return -EIO;
		tail = bn;
		count++;
		pos += n;
	}
	/* GEN45: BN count is in word 1. Commit length last, then wake thread 1. */
	writel(0, pd);
	iowrite32be(BIT(30) | tail, pd + 8);
	iowrite32be(BIT(30) | head, pd + 12);
	iowrite32be(32 + (h->port << 6), h->io + DEST);
	wmb();
	iowrite32be(BIT(31) | (count << 14) | len, pd + 4);
	wmb();
	writel(1, h->io + RNR + 4);
	h->submitted++;
	return 0;
}

static netdev_tx_t transmit(struct sk_buff *skb, struct net_device *dev)
{
	struct hg *h = netdev_priv(dev);

	if (skb->len > MAX_FRAME || skb_linearize(skb)) {
		dev_kfree_skb_any(skb);
		DEV_STATS_INC(dev, tx_dropped);
		return NETDEV_TX_OK;
	}
	if (skb_put_padto(skb, ETH_ZLEN)) {
		DEV_STATS_INC(dev, tx_dropped);
		return NETDEV_TX_OK;
	}
	spin_lock_bh(&h->lock);
	if (!h->active || !tx_ready(h)) {
		netif_stop_queue(dev);
		spin_unlock_bh(&h->lock);
		return NETDEV_TX_BUSY;
	}
	if (send_frame(h, skb->data, skb->len)) {
		DEV_STATS_INC(dev, tx_errors);
		fault(h);
	} else {
		dev_sw_netstats_tx_add(dev, 1, skb->len);
	}
	spin_unlock_bh(&h->lock);
	dev_consume_skb_any(skb);
	return NETDEV_TX_OK;
}

/* One shared FIFO: bind once, never redirect queued traffic to another MAC. */
static int linked_port(struct hg *h)
{
	int i, port = -1;

	for (i = 0; i < NUM_MACS; i++) {
		u32 mode = readl(h->io + MAC(i) + 0x44);

		if (!(mode & BIT(5)))
			continue;
		if (port >= 0 || mode != MAC_LINK_1000_FULL)
			return -1;
		port = i;
	}
	if (port < 0 || (h->port != NUM_MACS && h->port != port) ||
	    readl(h->io + 0x89803c + 0x400 * port) != 3 ||
	    readl(h->io + 0x898004 + 0x400 * port) != port * 0x101)
		return -1;
	return port;
}

static void check_link(struct work_struct *work)
{
	struct hg *h = container_of(to_delayed_work(work), struct hg, link_work);
	struct net_device *dev = h->dev;
	void __iomem *cmd;
	int port;

	spin_lock_bh(&h->lock);
	if (h->failed)
		goto out;
	port = linked_port(h);
	if (h->active) {
		if (port >= 0)
			goto again;
		h->active = false;
		netif_stop_queue(dev);
		netif_carrier_off(dev);
		writel(MAC_IDLE, h->io + MAC(h->port) + 8);
		hrtimer_cancel(&h->tick);
		netdev_info(dev, "MAC%u link down or ambiguous\n", h->port);
		goto again;
	}
	if (port < 0 || (ioread32be(h->io + TX + 4) & 0x3fff))
		goto again;
	cmd = h->io + MAC(port) + 8;
	if (readl(cmd) != MAC_IDLE)
		goto again;
	if (h->port == NUM_MACS) {
		h->port = port;
		h->submitted = readb(h->io + DONE(port));
	}
	writel(MAC_IDLE | 3, cmd);
	if (readl(cmd) != (MAC_IDLE | 3)) {
		fault(h);
		goto out;
	}
	h->active = true;
	netif_carrier_on(dev);
	netif_wake_queue(dev);
	hrtimer_start(&h->tick, ns_to_ktime(TICK_NS), HRTIMER_MODE_REL);
	netdev_info(dev, "BCM6855 CFE2 MAC%u 1000/full egress=%u\n",
		    h->port, h->submitted);
again:
	schedule_delayed_work(&h->link_work, HZ);
out:
	spin_unlock_bh(&h->lock);
}

static int start(struct net_device *dev)
{
	struct hg *h = netdev_priv(dev);

	if (h->failed)
		return -EIO;
	napi_enable(&h->napi);
	netif_stop_queue(dev);
	schedule_delayed_work(&h->link_work, 0);
	return 0;
}

static int stop(struct net_device *dev)
{
	struct hg *h = netdev_priv(dev);

	cancel_delayed_work_sync(&h->link_work);
	hrtimer_cancel(&h->tick);
	napi_disable(&h->napi);
	netif_tx_disable(dev);
	netif_carrier_off(dev);
	if (h->active) {
		writel(MAC_IDLE, h->io + MAC(h->port) + 8);
		h->active = false;
	}
	return 0;
}

static const struct net_device_ops ops = {
	.ndo_open = start,
	.ndo_stop = stop,
	.ndo_start_xmit = transmit,
	.ndo_get_stats64 = dev_get_tstats64,
	.ndo_set_mac_address = eth_mac_addr,
	.ndo_validate_addr = eth_validate_addr,
};

static void cfe2_get_drvinfo(struct net_device *dev, struct ethtool_drvinfo *info)
{
	strscpy(info->driver, KBUILD_MODNAME, sizeof(info->driver));
	strscpy(info->bus_info, dev_name(dev->dev.parent), sizeof(info->bus_info));
	snprintf(info->fw_version, sizeof(info->fw_version), "CFE2 %08x", CFE2_CRC);
}

static int cfe2_get_link_ksettings(struct net_device *dev,
				   struct ethtool_link_ksettings *cmd)
{
	bool up = netif_carrier_ok(dev);

	ethtool_link_ksettings_add_link_mode(cmd, supported, TP);
	ethtool_link_ksettings_add_link_mode(cmd, supported, 1000baseT_Full);
	ethtool_link_ksettings_add_link_mode(cmd, supported, Autoneg);
	cmd->base.port = PORT_TP;
	cmd->base.autoneg = AUTONEG_ENABLE;
	cmd->base.speed = up ? SPEED_1000 : SPEED_UNKNOWN;
	cmd->base.duplex = up ? DUPLEX_FULL : DUPLEX_UNKNOWN;
	return 0;
}

static const char cfe2_stats[][ETH_GSTRING_LEN] = {
	"mac_port", "mac_rx_packets", "mac_rx_bytes", "mac_rx_broadcast",
	"mac_rx_fcs_errors", "rx_fifo_slot", "tx_pending", "datapath_failed",
};

static int cfe2_get_sset_count(struct net_device *dev, int sset)
{
	if (sset != ETH_SS_STATS)
		return -EOPNOTSUPP;
	return ARRAY_SIZE(cfe2_stats);
}

static void cfe2_get_strings(struct net_device *dev, u32 sset, u8 *data)
{
	if (sset == ETH_SS_STATS)
		memcpy(data, cfe2_stats, sizeof(cfe2_stats));
}

static void cfe2_get_stats(struct net_device *dev, struct ethtool_stats *stats,
			   u64 *data)
{
	struct hg *h = netdev_priv(dev);

	memset(data, 0, sizeof(*data) * ARRAY_SIZE(cfe2_stats));
	spin_lock_bh(&h->lock);
	data[0] = h->port;
	if (h->port < NUM_MACS) {
		void __iomem *mac = h->io + MAC(h->port);

		data[1] = readl(mac + 0x450);
		data[2] = readl(mac + 0x458);
		data[3] = readl(mac + 0x468);
		data[4] = readl(mac + 0x470);
		data[6] = (u8)(h->submitted - readb(h->io + DONE(h->port)));
	}
	data[5] = h->next;
	data[7] = h->failed;
	spin_unlock_bh(&h->lock);
}

static const struct ethtool_ops cfe2_ethtool_ops = {
	.get_drvinfo = cfe2_get_drvinfo,
	.get_link = ethtool_op_get_link,
	.get_link_ksettings = cfe2_get_link_ksettings,
	.get_sset_count = cfe2_get_sset_count,
	.get_strings = cfe2_get_strings,
	.get_ethtool_stats = cfe2_get_stats,
};

static int cfe2_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct resource *res;
	struct net_device *lan;
	struct hg *h;
	int rc;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!of_machine_is_compatible("brcm,bcm6855") || !res ||
	    res->start != CFE2_BASE || resource_size(res) != CFE2_SIZE)
		return -ENODEV;
	lan = devm_alloc_etherdev(dev, sizeof(*h));
	if (!lan)
		return -ENOMEM;
	SET_NETDEV_DEV(lan, dev);
	h = netdev_priv(lan);
	h->dev = lan;
	h->port = NUM_MACS;
	h->io = devm_ioremap_resource(dev, res);
	if (IS_ERR(h->io))
		return PTR_ERR(h->io);
	rc = identify(h);
	if (rc)
		return dev_err_probe(dev, rc, "invalid BCM6855 CFE2 handoff\n");
	rc = of_get_ethdev_address(dev->of_node, lan);
	if (rc == -EPROBE_DEFER)
		return rc;
	if (rc)
		eth_hw_addr_random(lan);
	spin_lock_init(&h->lock);
	INIT_DELAYED_WORK(&h->link_work, check_link);
	hrtimer_setup(&h->tick, tick, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	netif_napi_add(lan, &h->napi, poll_rx);
	lan->netdev_ops = &ops;
	lan->ethtool_ops = &cfe2_ethtool_ops;
	lan->pcpu_stat_type = NETDEV_PCPU_STAT_TSTATS;
	lan->max_mtu = ETH_DATA_LEN;
	netif_carrier_off(lan);
	return devm_register_netdev(dev, lan);
}

static const struct of_device_id cfe2_of_match[] = {
	{ .compatible = "brcm,bcm6855-cfe2" },
	{}
};
MODULE_DEVICE_TABLE(of, cfe2_of_match);

static struct platform_driver cfe2_driver = {
	.probe = cfe2_probe,
	.driver = {
		.name = "bcm6855-cfe2",
		.of_match_table = cfe2_of_match,
	},
};
module_platform_driver(cfe2_driver);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Broadcom BCM6855 CFE2 Ethernet handoff");
