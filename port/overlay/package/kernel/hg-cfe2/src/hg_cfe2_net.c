// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * HG3142F BCM6855 CFE2: single linked GPHY, U-Boot handoff only.
 * Hardware reference: Broadcom u-boot-2019.07/drivers/net/bcmbca/xrdp/
 * bcmbca_xrdp_api.c, rdd_data_structures.h (GEN45), rdp_drv_sbpm.c.
 * No DDR DMA pool, firmware upload, PHY reset or BBH reconfiguration.
 */
#include <linux/crc32.h>
#include <linux/etherdevice.h>
#include <linux/hrtimer.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/module.h>
#include <linux/of.h>

#define BASE 0x82000000
#define SIZE 0x8ac000
#define SRAM 0x700000
#define RNR 0x800000
#define SBPM 0x8a1000
#define MAC(p) (0x8a8000 + (p) * 0x1000)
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
	void __iomem *io;
	struct napi_struct napi;
	struct hrtimer tick;
	spinlock_t lock; /* SBPM has one command/reply channel for the CPU */
	u32 saved_cmd;
	u8 port, next, submitted;
	bool failed;
};

static struct net_device *lan;

static int identify(struct hg *h)
{
	static const struct { u16 off; u32 value; } ctx[] = {
		{0, 0x4c}, {0x24, 0x04000000}, {0x28, 18}, {0x2c, 0},
		{0x40, 0x140}, {0x44, 0x800}, {0x80, 0xb4}, {0xa0, 0x50}, {0xa4, 0xdc}
	};
	void __iomem *io = h->io;
	u32 i, crc = ~0U, linked = 0;

	for (i = 0; i < ARRAY_SIZE(ctx); i++)
		if (ioread32be(io + SRAM + 0x18000 + ctx[i].off) != ctx[i].value)
			return -ENODEV;
	for (i = 0x10000; i < 0x18000; i += 4) {
		__le32 v = cpu_to_le32(readl(io + SRAM + i));

		crc = crc32_le(crc, (u8 *)&v, 4);
	}
	if ((crc ^ ~0U) != 0x350fd58d || readl(io + RNR) != 0x0101f301 ||
	    readl(io + RNR + 0x44) != 0x820 || readl(io + 0x880004) != 0x1fbf)
		return -ENODEV;
	for (i = 0; i < 4; i++) {
		if (readl(io + MAC(i) + 8) != 0x018000d8)
			return -EBUSY;
		if (readl(io + MAC(i) + 0x44) & BIT(5)) {
			linked++;
			h->port = i;
		}
	}
	if (linked != 1 || readl(io + MAC(h->port) + 0x44) != 0x3a ||
	    readl(io + 0x89803c + 0x400 * h->port) != 3 ||
	    readl(io + 0x898004 + 0x400 * h->port) != h->port * 0x101 ||
	    (ioread32be(io + TX + 4) & 0x3fff))
		return -EBUSY;
	h->saved_cmd = readl(io + MAC(h->port) + 8);
	h->submitted = readb(io + DONE(h->port));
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
	netdev_err(lan, "SBPM cmd=%x req=%08x reply=%08x\n", off, request, v);
	return -EIO;
}

/* Once a command times out ownership is ambiguous. Never retry a free. */
static void fault(struct hg *h)
{
	WRITE_ONCE(h->failed, true);
	writel(h->saved_cmd, h->io + MAC(h->port) + 8);
	netif_stop_queue(lan);
	netif_carrier_off(lan);
	netdev_err(lan, "datapath stopped at RX slot %u\n", h->next);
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
		netdev_err(lan, "unexpected PD %08x %08x %08x\n", a, b, c);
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
	int count;

	for (count = 0; count < budget; count++) {
		struct sk_buff *skb = NULL;
		int rc;

		spin_lock(&h->lock);
		if (!h->failed && netif_queue_stopped(lan) && tx_ready(h))
			netif_wake_queue(lan);
		rc = h->failed ? 0 : rx_one(h, &skb);
		if (rc < 0) {
			lan->stats.rx_errors++;
			fault(h);
		}
		spin_unlock(&h->lock);
		if (rc <= 0)
			break;
		if (!skb) {
			lan->stats.rx_dropped++;
			continue;
		}
		lan->stats.rx_packets++;
		lan->stats.rx_bytes += skb->len;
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
		dev->stats.tx_dropped++;
		return NETDEV_TX_OK;
	}
	if (skb_put_padto(skb, ETH_ZLEN)) {
		dev->stats.tx_dropped++;
		return NETDEV_TX_OK;
	}
	spin_lock_bh(&h->lock);
	if (h->failed || !tx_ready(h)) {
		netif_stop_queue(dev);
		spin_unlock_bh(&h->lock);
		return NETDEV_TX_BUSY;
	}
	if (send_frame(h, skb->data, skb->len)) {
		dev->stats.tx_errors++;
		fault(h);
	} else {
		dev->stats.tx_packets++;
		dev->stats.tx_bytes += skb->len;
	}
	spin_unlock_bh(&h->lock);
	dev_consume_skb_any(skb);
	return NETDEV_TX_OK;
}

static int start(struct net_device *dev)
{
	struct hg *h = netdev_priv(dev);
	void __iomem *cmd = h->io + MAC(h->port) + 8;

	if (h->failed || readl(cmd) != h->saved_cmd ||
	    readl(cmd + 0x3c) != 0x3a)
		return -ENODEV;
	writel(h->saved_cmd | 3, cmd);
	if (readl(cmd) != (h->saved_cmd | 3)) {
		writel(h->saved_cmd, cmd);
		return -EIO;
	}
	napi_enable(&h->napi);
	netif_carrier_on(dev);
	netif_start_queue(dev);
	hrtimer_start(&h->tick, ns_to_ktime(TICK_NS), HRTIMER_MODE_REL);
	return 0;
}

static int stop(struct net_device *dev)
{
	struct hg *h = netdev_priv(dev);

	hrtimer_cancel(&h->tick);
	napi_disable(&h->napi);
	netif_tx_disable(dev);
	netif_carrier_off(dev);
	writel(h->saved_cmd, h->io + MAC(h->port) + 8);
	return 0;
}

static const struct net_device_ops ops = {
	.ndo_open = start,
	.ndo_stop = stop,
	.ndo_start_xmit = transmit,
	.ndo_set_mac_address = eth_mac_addr,
	.ndo_validate_addr = eth_validate_addr,
};

static int __init hg_init(void)
{
	struct hg *h;
	int rc;

	if (!of_machine_is_compatible("fiberhome,mb4784w") ||
	    !of_machine_is_compatible("brcm,bcm96855"))
		return -ENODEV;
	if (!request_mem_region(BASE, SIZE, "hg_cfe2_net"))
		return -EBUSY;
	lan = alloc_etherdev(sizeof(*h));
	if (!lan) {
		rc = -ENOMEM;
		goto release;
	}
	h = netdev_priv(lan);
	h->io = ioremap(BASE, SIZE);
	if (!h->io) {
		rc = -ENOMEM;
		goto free;
	}
	rc = identify(h);
	if (rc)
		goto unmap;
	spin_lock_init(&h->lock);
	hrtimer_setup(&h->tick, tick, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	netif_napi_add(lan, &h->napi, poll_rx);
	lan->netdev_ops = &ops;
	strscpy(lan->name, "cfe%d", IFNAMSIZ);
	lan->max_mtu = ETH_DATA_LEN;
	eth_hw_addr_random(lan);
	netif_carrier_off(lan);
	rc = register_netdev(lan);
	if (!rc) {
		netdev_info(lan, "BCM6855 CFE2 MAC%u 1000/full egress=%u\n",
			    h->port, h->submitted);
		return 0;
	}
	netif_napi_del(&h->napi);
unmap:
	iounmap(h->io);
free:
	free_netdev(lan);
release:
	release_mem_region(BASE, SIZE);
	return rc;
}

static void __exit hg_exit(void)
{
	struct hg *h = netdev_priv(lan);

	unregister_netdev(lan);
	netif_napi_del(&h->napi);
	iounmap(h->io);
	free_netdev(lan);
	release_mem_region(BASE, SIZE);
}
module_init(hg_init);
module_exit(hg_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("HG3142F BCM6855 CFE2 single-port Ethernet experiment");
