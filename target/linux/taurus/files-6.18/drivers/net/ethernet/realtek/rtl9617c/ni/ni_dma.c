// SPDX-License-Identifier: GPL-2.0-or-later
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/skbuff.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "ni.h"
#include "rtl9617c-wifi-format.h"

#define DMA_CTRL			0x000
#define DMA_CTRL_ENABLE			BIT(0)
#define DMA_CTRL_RUN			(BIT(0) | GENMASK(3, 2) | BIT(4))
#define DMA_CTRL_RESET			BIT(8)
#define DMA_AXI_USER_SELECT		0x014
#define DMA_AXI_USER_SELECT_ALL_PAT1	0x55555555U
#define DMA_AXI_USER_SEL_SHIFT(vp)	((vp) * 2)
#define DMA_AXI_USER_SEL_MASK(vp)	(GENMASK(1, 0) << \
					 DMA_AXI_USER_SEL_SHIFT(vp))
#define DMA_AXI_USER_SEL_PAT1(vp)	(1U << DMA_AXI_USER_SEL_SHIFT(vp))
#define DMA_AXI_USER_PATTERN0		0x018
#define DMA_AXI_USER_PATTERN1		0x01c
#define DMA_AXI_USER_PATTERN2		0x020
#define DMA_AXI_USER_PATTERN3		0x024
#define DMA_AXI_USER_PATTERN1_INIT	0x02008080
#define DMA_LSO_TX_DES_WORD0		0x040
#define DMA_LSO_TX_DES_WORD1		0x044
#define DMA_LSO_PARA_WORD0		0x048
#define DMA_LSO_PARA_WORD1		0x04c
#define DMA_LSO_DEBUG0			0x050
#define DMA_LSO_DEBUG0_FSM_MASK		GENMASK(6, 4)
#define DMA_LSO_DEBUG0_FSM_STUCK	5U
#define DMA_LSO_DEBUG1			0x054
#define DMA_LSO_DEBUG2			0x058
#define DMA_GLB_CCI_MAP			0x0c8
#define DMA_GLB_CCI_MAP_INIT		2U
#define DMA_VP_COUNT			12U
#define DMA_VP(n)			(0x100 + (n) * 0xa0)
#define DMA_VP_ENABLE			0x00
#define DMA_VP_ENABLE_EN		BIT(0)
#define DMA_VP_ENABLE_ALL		0xffU
#define DMA_VP_BASE_ACCESS		0x04
#define DMA_VP_BASE_ACCESS_BUSY		BIT(31)
#define DMA_VP_BASE_ACCESS_WRITE	BIT(30)
#define DMA_VP_BASE_HIGH		0x08
#define DMA_VP_BASE_HIGH_INIT		2
#define DMA_VP_BASE_LOW			0x0c
#define DMA_VP_WRITE			0x18
#define DMA_VP_READ			0x1c
#define DMA_VP_IRQ_ENABLE		0x64
#define DMA_VP_MISC_IRQ			0x68
#define DMA_VP_MISC_IRQ_TX		BIT(0)
#define DMA_VP_HEADER_A			0x78
#define DMA_VP_HEADER_A_LDPID		GENMASK(8, 3)
#define DMA_VP_HEADER_A_FEBYPASS	BIT(9)
#define DMA_SS_CTRL			0x900
#define DMA_SS_CTRL_EN			BIT(31)
#define DMA_AXI_CONFIG			0xd80
#define DMA_AXI_CONFIG_MASK		GENMASK(14, 0)
#define DMA_AXI_CONFIG_INIT		0x7aff
#define DMA_AFT_CTRL			0xf00
#define DMA_AFT_CTRL_RESET		BIT(31)
#define DMA_AFT_CTRL_LIMIT_MASK		GENMASK(17, 4)
#define DMA_AFT_CTRL_LIMIT		64
#define DMA_AFT_CTRL_INIT		(FIELD_PREP(DMA_AFT_CTRL_LIMIT_MASK, \
						    DMA_AFT_CTRL_LIMIT) | \
					 BIT(0))
#define DMA_AXI_REO_CHANNELS		5U
#define DMA_AXI_REO_STRIDE		0x80U
#define DMA_AXI_REO_ORIG_ID		15U

#define DMA_DESC_CTRL			0x61000000
#define DMA_DESC_CTRL_OAM		0x61000000
#define DMA_DESC_ACE_LOW		0x02U
#define DMA_DESC_ACE_HIGH		0x03U
#define DMA_DESC_LEN_SHIFT		8
#define DMA_MIN_FRAME			60U

#define DMA_DESC_RING_SIZE		(RTL_NI_DMA_ENTRIES * \
					 sizeof(struct rtl_ni_dma_desc))
#define DMA_HDR_RING_SIZE		(RTL_NI_DMA_ENTRIES * RTL_NI_DMA_HDR_LEN)
#define DMA_BUF_RING_SIZE		(RTL_NI_DMA_ENTRIES * RTL_NI_DMA_BUF_SIZE)

/* OEM ca_ni_dmalso_vp_sel uses VP 8 for CPU0 and VPs 1..3 for CPUs 1..3. */
static const unsigned int rtl_ni_dma_vps[RTL_NI_TX_RINGS] = {
	RTL_NI_DMA_VP, 1, 2, 3,
};

/*
 * Descriptor shape switches (RE-1 section 6, steps S1/S2) and the TX offload
 * switches (S4/S5).  Every one of them defaults to the pre-offload behaviour:
 *
 *   /sys/module/rtl9617c_ni/parameters/hdr_layout_oem  (default 1)
 *   /sys/module/rtl9617c_ni/parameters/hdr_a_full      (default 0)
 *   /sys/module/rtl9617c_ni/parameters/tx_csum         (default 0)
 *   /sys/module/rtl9617c_ni/parameters/tso             (default 0)
 *   /sys/module/rtl9617c_ni/parameters/tso_v6          (default 0)
 *
 * S1 is a structure change only: the OEM and pre-S1 encoders emit identical
 * bytes (asserted by tests/tx-dma-layout.py).  S2 turns header_a into an
 * explicitly packed OEM word.  hdr_a_full defaults to 0 so the pre-S2 rule
 * still applies (pkt_size is filled only when the caller left the field empty)
 * until a board has validated the padded-OMCI pkt_size change; an offloaded
 * frame always gets an authoritative pkt_size.
 *
 * lso_para0 is zero unless rtl_ni_tx_offload_prepare() sets it, so by default
 * the hardware keeps sending one plain descriptor per frame.  lso_para1 is the
 * frame length without the 16-byte buffer header; that matches the OEM, which
 * writes the payload length to lso_para1 and adds hdr_len only to the
 * descriptor length field:
 *
 *   ca_ni_start_xmit_buf.constprop.0 @0x1aabf0 (re-checked with REA):
 *     uVar17 = param_2 & 0xffff;  puVar28[0] = lso_para0;  puVar28[1] = uVar17;
 *     ctrl = local_50 | ((param_2 + iVar22) & 0xffff) << 8;   iVar22 = 0x10
 *
 * so no len+16 correction belongs in lso_para1.
 */
static bool hdr_layout_oem = true;
module_param(hdr_layout_oem, bool, 0644);
MODULE_PARM_DESC(hdr_layout_oem,
		 "1 = OEM layout (lso_para0@+0, lso_para1@+4, header_a@+8), 0 = pre-S1");

static bool hdr_a_full;
module_param(hdr_a_full, bool, 0644);
MODULE_PARM_DESC(hdr_a_full,
		 "Fill every header_a field (pkt/cos/ldpid/lspid/type/fe); 0 = pre-S2");

/*
 * TX offload switches.  Writing to /sys/module/rtl9617c_ni/parameters/{tx_csum,
 * tso,tso_v6} also triggers netdev_update_features() on every registered NI
 * port so the offloads can be toggled at runtime without a reboot.
 */
static int rtl_ni_offload_param_set(const char *val,
				    const struct kernel_param *kp)
{
	int ret = param_set_bool(val, kp);

	if (!ret)
		rtl_ni_ports_update_features();
	return ret;
}

static const struct kernel_param_ops rtl_ni_offload_param_ops = {
	.set = rtl_ni_offload_param_set,
	.get = param_get_bool,
};

bool rtl_ni_tx_csum = true;
module_param_cb(tx_csum, &rtl_ni_offload_param_ops, &rtl_ni_tx_csum, 0644);
MODULE_PARM_DESC(tx_csum,
		 "Advertise and use TX TCP/UDP checksum offload (default 1)");

bool rtl_ni_tso = true;
module_param_cb(tso, &rtl_ni_offload_param_ops, &rtl_ni_tso, 0644);
MODULE_PARM_DESC(tso,
		 "Advertise and use IPv4/TCP segmentation offload (default 1)");

bool rtl_ni_tso_v6 = true;
module_param_cb(tso_v6, &rtl_ni_offload_param_ops, &rtl_ni_tso_v6, 0644);
MODULE_PARM_DESC(tso_v6,
		 "Also allow IPv6/TCP segmentation offload (default 1)");

/*
 * Multi-descriptor TX SG is disabled by default: on Taurus RTL9617C silicon,
 * concurrent multi-descriptor ARM TX alongside WFO PE0 uplink (VP 9/10) can
 * cross-contaminate frames across VPs and wedge DMA_LSO mid-descriptor.
 * Single-descriptor TX across all 4 per-CPU VPs {8,1,2,3} runs lock-free at
 * full line rate alongside WFO with zero cross-VP corruption or stalls.
 */
bool rtl_ni_tx_sg;
module_param_cb(tx_sg, &rtl_ni_offload_param_ops, &rtl_ni_tx_sg, 0644);
MODULE_PARM_DESC(tx_sg,
		 "Zero-copy multi-descriptor TX scatter-gather + 64 KiB TSO (default 0)");

bool rtl_ni_tx_multivp = true;
module_param_cb(tx_multivp, &rtl_ni_offload_param_ops, &rtl_ni_tx_multivp, 0644);
MODULE_PARM_DESC(tx_multivp,
		 "Use 4 per-CPU DMA LSO virtual ports {8,1,2,3} for TX (default 1)");

/*
 * Taurus DSU ACE coherency split between L3QM RX and DMA_LSO TX:
 * - L3QM RX (ace_rx, default 1) uses its dedicated AXIM2 master and is proven
 *   bit-exact and deadlock-free alongside WFO PE0/PE1, saving ~14% RX softirq.
 * - DMA_LSO TX (ace_tx, default 0) shares the DMA_LSO engine and AXI path with
 *   WFO PE0 uplink VPs 9/10 (non-ACE Pattern 0); skipping DC CVAC on CPU VPs
 *   (ACE Pattern 1) triggers a silent 4-core hard lockup (<1s on 5G upload),
 *   even with tx_multivp=0 or minimal DMA_AXI_CONFIG outtrans. With 64 KiB TSO
 *   amortization, explicit TX dma_sync_single_for_device() keeps full 2.5G
 *   line rate safely.
 */
bool rtl_ni_ace_rx = true;
module_param_named(ace_rx, rtl_ni_ace_rx, bool, 0644);
MODULE_PARM_DESC(ace_rx,
		 "Skip CPU cache sync on Taurus DSU ACE L3QM RX rings (default 1)");

bool rtl_ni_ace_tx;
module_param_named(ace_tx, rtl_ni_ace_tx, bool, 0644);
MODULE_PARM_DESC(ace_tx,
		 "Skip CPU cache sync on Taurus DSU ACE DMA_LSO TX rings (default 0; unsafe with WFO)");

static int rtl_ni_ace_coherent_set(const char *val,
				   const struct kernel_param *kp)
{
	bool en = false;
	struct kernel_param tmp = { .arg = &en };
	int ret = param_set_bool(val, &tmp);

	if (!ret) {
		WRITE_ONCE(rtl_ni_ace_rx, en);
		WRITE_ONCE(rtl_ni_ace_tx, en);
	}
	return ret;
}

static int rtl_ni_ace_coherent_get(char *buffer,
				   const struct kernel_param *kp)
{
	bool both = READ_ONCE(rtl_ni_ace_rx) && READ_ONCE(rtl_ni_ace_tx);
	struct kernel_param tmp = { .arg = &both };

	return param_get_bool(buffer, &tmp);
}

static const struct kernel_param_ops rtl_ni_ace_coherent_ops = {
	.set = rtl_ni_ace_coherent_set,
	.get = rtl_ni_ace_coherent_get,
};
module_param_cb(ace_coherent, &rtl_ni_ace_coherent_ops, NULL, 0644);
MODULE_PARM_DESC(ace_coherent,
		 "Legacy toggle setting both ace_rx and ace_tx (default ace_rx=1, ace_tx=0)");

static int rtl_ni_tx_deepq_param_set(const char *val,
				     const struct kernel_param *kp)
{
	int ret = param_set_bool(val, kp);

	if (!ret)
		rtl_ni_ports_deepq_apply();
	return ret;
}

static const struct kernel_param_ops rtl_ni_tx_deepq_param_ops = {
	.set = rtl_ni_tx_deepq_param_set,
	.get = param_get_bool,
};

bool rtl_ni_tx_deepq = true;
module_param_cb(tx_deepq, &rtl_ni_tx_deepq_param_ops, &rtl_ni_tx_deepq, 0644);
MODULE_PARM_DESC(tx_deepq,
		 "Route CPU LAN TX through L3QM LAN DeepQ (default 1)");

/* BEGIN rtl-ni-tx-hdr (tests/tx-dma-layout.py extracts this region verbatim) */

#define RTL_NI_ETH_HLEN			14
#define RTL_NI_VLAN_HLEN		4
#define RTL_NI_PPPOE_HLEN		8
#define RTL_NI_IPV4_MIN_HLEN		20
#define RTL_NI_IPV6_HLEN		40
#define RTL_NI_TCP_MIN_HLEN		20
#define RTL_NI_UDP_HLEN			8
#define RTL_NI_IPV6_EXT_MAX		4

#define RTL_NI_ETH_P_IP			0x0800
#define RTL_NI_ETH_P_IPV6		0x86dd
#define RTL_NI_ETH_P_PPP_SES		0x8864
#define RTL_NI_ETH_P_8021Q		0x8100
#define RTL_NI_ETH_P_8021AD		0x88a8
#define RTL_NI_ETH_P_QINQ_OLD		0x9100
#define RTL_NI_PPP_IP			0x0021
#define RTL_NI_PPP_IPV6			0x0057
#define RTL_NI_IPPROTO_TCP		6
#define RTL_NI_IPPROTO_UDP		17
#define RTL_NI_IPPROTO_FRAG		44
#define RTL_NI_IPV6_EXT_HOP		0
#define RTL_NI_IPV6_EXT_ROUTE		43
#define RTL_NI_IPV6_EXT_AH		51
#define RTL_NI_IPV6_EXT_DST		60

/* IPv4 fragment flags (frag_off): MF plus the 13-bit offset. */
#define RTL_NI_IPV4_FRAG_MASK		0x3fff
/* PPPoE session version/type byte (RFC 2516). */
#define RTL_NI_PPPOE_VT			0x11

#define RTL_NI_LSO_PARA1_LEN_MASK	GENMASK(15, 0)
#define RTL_NI_HDR_A_LOW_COS_MASK	0x7u
#define RTL_NI_HDR_A_LOW_LDPID_SHIFT	3
#define RTL_NI_HDR_A_LOW_LDPID_MASK	0x3fu
#define RTL_NI_HDR_A_LOW_LSPID_SHIFT	9
#define RTL_NI_HDR_A_LOW_LSPID_MASK	0x3fu
#define RTL_NI_HDR_A_LOW_FE_BYPASS_SHIFT 29
#define RTL_NI_HDR_A_LOW_FE_BYPASS_MASK	0x1u
#define RTL_NI_HDR_A_LOW_HDR_TYPE_SHIFT 30
#define RTL_NI_HDR_A_LOW_HDR_TYPE_MASK	0x3u

#define RTL_NI_CSUM_FOLD_MASK		0xffffu
#define RTL_NI_UDP_CSUM_ZERO		0xffffu

static u16 rtl_ni_be16(const u8 *p)
{
	return (u16)((p[0] << 8) | p[1]);
}

/*
 * Pack the OEM TX buffer header for one frame.
 *
 * header_high is the word the ring buffer carries at +8 and header_low the one
 * at +12, so in the OEM 64-bit view header_high is the low half and header_low
 * the high half.  S1 keeps that mapping because it is exactly what places cos,
 * ldpid, lspid, pkt_size and fe_bypass on the OEM bit positions (RE-1 2.5):
 * the high half's [2:0] is cos[34:32], [8:3] is ldpid[40:35], [14:9] is
 * lspid[46:41], [28:15] is pkt_size[60:47], bit 29 is fe_bypass[61] and bits
 * [31:30] are hdr_type[63:62].
 *
 * pkt_size is the number of bytes the DMA engine moves for this frame: the
 * prefix plus the payload, padding included, and excluding the 16-byte buffer
 * header and the FCS.  That is the value the descriptor length field carries.
 */
void rtl_ni_tx_hdr_build(struct rtl_ni_tx_hdr *hdr,
			 const struct rtl9617c_ni_frame *frame,
			 unsigned int len, bool full_header)
{
	u64 header_a = ((u64)frame->header_low << 32) | frame->header_high;
	u32 pkt_size = len & RTL_NI_HDR_A_PKT_SIZE_MAX;
	u32 low = frame->header_low;

	if (full_header) {
		header_a &= ~(RTL_NI_HDR_A_COS | RTL_NI_HDR_A_LDPID |
			      RTL_NI_HDR_A_LSPID | RTL_NI_HDR_A_PKT_SIZE |
			      RTL_NI_HDR_A_FE_BYPASS | RTL_NI_HDR_A_HDR_TYPE);
		header_a |= FIELD_PREP(RTL_NI_HDR_A_COS,
				       low & RTL_NI_HDR_A_LOW_COS_MASK);
		header_a |= FIELD_PREP(RTL_NI_HDR_A_LDPID,
				       (low >> RTL_NI_HDR_A_LOW_LDPID_SHIFT) &
				       RTL_NI_HDR_A_LOW_LDPID_MASK);
		header_a |= FIELD_PREP(RTL_NI_HDR_A_LSPID,
				       (low >> RTL_NI_HDR_A_LOW_LSPID_SHIFT) &
				       RTL_NI_HDR_A_LOW_LSPID_MASK);
		header_a |= FIELD_PREP(RTL_NI_HDR_A_PKT_SIZE, pkt_size);
		header_a |= FIELD_PREP(RTL_NI_HDR_A_FE_BYPASS,
				       (low >> RTL_NI_HDR_A_LOW_FE_BYPASS_SHIFT) &
				       RTL_NI_HDR_A_LOW_FE_BYPASS_MASK);
		header_a |= FIELD_PREP(RTL_NI_HDR_A_HDR_TYPE,
				       (low >> RTL_NI_HDR_A_LOW_HDR_TYPE_SHIFT) &
				       RTL_NI_HDR_A_LOW_HDR_TYPE_MASK);
	} else if (!(header_a & RTL_NI_HDR_A_PKT_SIZE)) {
		header_a |= FIELD_PREP(RTL_NI_HDR_A_PKT_SIZE, pkt_size);
	}

	hdr->lso_para0 = 0;
	hdr->lso_para1 = len & RTL_NI_LSO_PARA1_LEN_MASK;
	hdr->header_a = header_a;
}

/*
 * Emit the 16-byte buffer header.  oem_layout selects the OEM single 64-bit
 * header_a word at +8; the fallback writes the same bytes as the pre-S1 pairs
 * (low half at +8, high half at +12), which is why S1 is behaviour neutral.
 * Callers memset the header area first, so the fallback need not touch +0.
 */
void rtl_ni_tx_hdr_write(u8 *buf, const struct rtl_ni_tx_hdr *hdr,
			 bool oem_layout)
{
	if (oem_layout) {
		put_unaligned_le32(hdr->lso_para0, buf + 0);
		put_unaligned_le32(hdr->lso_para1, buf + 4);
		put_unaligned_le64(hdr->header_a, buf + 8);
		return;
	}

	put_unaligned_le32(hdr->lso_para1, buf + 4);
	put_unaligned_le32((u32)hdr->header_a, buf + 8);
	put_unaligned_le32((u32)(hdr->header_a >> 32), buf + 12);
}

/*
 * Encode the DMA LSO TX descriptor control word (ca-ne.ko
 * __ca_ni_start_xmit_by_specific_vp @0xa9178..0xa95f0):
 *  - [30]    sof (Start of Frame)
 *  - [29]    eof (End of Frame)
 *  - [24]    hp0 (16-byte buffer header present; hp1[31]=0)
 *  - [23:8]  16-bit segment byte length
 *  - [7:0]   ACE/DMA flag (0x02 for low-2G ACE data, 0x00 for OAM)
 *
 * Single-descriptor bounce: sof=1, eof=1, hp0=1 -> 0x61000002 (OAM: 0x61000000)
 * Multi-descriptor SG:
 *  - Desc 0 (16 B buffer header): sof=1, eof=0, hp0=1 -> 0x41001002
 *  - Desc 1..N-1 (middle segs):   sof=0, eof=0, hp0=0 -> 0x00000002 | (len<<8)
 *  - Desc N (last segment):       sof=0, eof=1, hp0=0 -> 0x20000002 | (len<<8)
 */
u32 rtl_ni_dma_desc_ctrl(unsigned int seg_len, bool sof, bool eof, bool hp0,
			 bool oam)
{
	u32 ctrl = (oam ? 0U : 2U) | ((seg_len & 0xffffU) << 8);

	if (sof)
		ctrl |= BIT(30);
	if (eof)
		ctrl |= BIT(29);
	if (hp0)
		ctrl |= BIT(24);
	return ctrl;
}

/*
 * Classify a frame for the LSO/checksum path.  This is the logic OEM hides
 * behind the misleadingly named rtk_dma_lso_checksum_select @0x1a6470, which
 * touches no register at all (RE-1 1.6): walk the L2 ethertype, PPPoE and
 * IPv6 extension headers, then require an unfragmented TCP or UDP header whose
 * length fields stay inside the frame.
 *
 * @head_len is the linearly readable prefix (skb_headlen(skb) for SG skbs) and
 * @total_len is the full wire frame length (skb->len).  All header byte reads
 * are bounded by @head_len while L3/L4 payload bounds validate against
 * @total_len.  When @gso is true, a zeroed IPv6 payload_len (or IPv4 tot_len)
 * on a 64 KiB GSO super-packet is derived from @total_len.
 *
 * Returns 0 when info describes an offloadable TCP/UDP frame, -EOPNOTSUPP
 * when the frame is well formed but must not be offloaded (non-IP, non-TCP/UDP,
 * fragmented), and -EINVAL when a header is malformed or truncated.
 */
int rtl_ni_tx_l4_parse_head(const u8 *data, unsigned int head_len,
			    unsigned int total_len, bool gso,
			    struct rtl_ni_tx_l4info *info)
{
	unsigned int off = RTL_NI_ETH_HLEN;
	unsigned int l4_off, l4_len, ihl, ip_end, ext, hdrs = 0, tags = 0;
	unsigned int len = total_len;
	u16 proto, frag, plen;
	u8 next;

	memset(info, 0, sizeof(*info));
	if (head_len > total_len || head_len < RTL_NI_ETH_HLEN)
		return -EINVAL;

	proto = rtl_ni_be16(data + 12);
	while (proto == RTL_NI_ETH_P_8021Q || proto == RTL_NI_ETH_P_8021AD ||
	       proto == RTL_NI_ETH_P_QINQ_OLD) {
		/* At most one outer and one inner tag, as QinQ allows. */
		if (head_len < off + RTL_NI_VLAN_HLEN || tags++ >= 2)
			return -EINVAL;
		proto = rtl_ni_be16(data + off + 2);
		off += RTL_NI_VLAN_HLEN;
	}

	if (proto == RTL_NI_ETH_P_PPP_SES) {
		u16 ppp;

		if (head_len < off + RTL_NI_PPPOE_HLEN)
			return -EINVAL;
		if (data[off] != RTL_NI_PPPOE_VT)
			return -EOPNOTSUPP;
		ppp = rtl_ni_be16(data + off + 6);
		/* PPPoE length counts the 2-byte PPP protocol field too. */
		plen = rtl_ni_be16(data + off + 4);
		if (gso && !plen && len > off + RTL_NI_PPPOE_HLEN) {
			/* GSO over PPPoE can leave length 0 for >64K payloads */
		} else {
			if (plen < 2 ||
			    (unsigned int)(plen - 2) > len - (off + RTL_NI_PPPOE_HLEN))
				return -EINVAL;
			len = off + RTL_NI_PPPOE_HLEN + (plen - 2);
		}
		info->pppoe = true;
		off += RTL_NI_PPPOE_HLEN;
		if (ppp == RTL_NI_PPP_IP)
			proto = RTL_NI_ETH_P_IP;
		else if (ppp == RTL_NI_PPP_IPV6)
			proto = RTL_NI_ETH_P_IPV6;
		else
			return -EOPNOTSUPP;
	}

	switch (proto) {
	case RTL_NI_ETH_P_IP: {
		unsigned int ip_total;

		if (head_len < off + RTL_NI_IPV4_MIN_HLEN)
			return -EINVAL;
		if ((data[off] >> 4) != 4)
			return -EINVAL;
		ihl = (data[off] & 0xf) * 4;
		if (ihl < RTL_NI_IPV4_MIN_HLEN || head_len < off + ihl)
			return -EINVAL;
		plen = rtl_ni_be16(data + off + 2);
		if (gso && !plen && len >= off + ihl)
			ip_total = len - off;
		else
			ip_total = plen;
		if (ip_total < ihl || ip_total > len - off)
			return -EINVAL;
		frag = rtl_ni_be16(data + off + 6);
		if (frag & RTL_NI_IPV4_FRAG_MASK)
			return -EOPNOTSUPP;
		info->ipv4 = true;
		info->l3_off = off;
		info->ip_len = ip_total;
		info->ip_proto = data[off + 9];
		l4_off = off + ihl;
		l4_len = ip_total - ihl;
		break;
	}

	case RTL_NI_ETH_P_IPV6: {
		unsigned int payload_len;

		if (head_len < off + RTL_NI_IPV6_HLEN ||
		    len < off + RTL_NI_IPV6_HLEN)
			return -EINVAL;
		if ((data[off] >> 4) != 6)
			return -EINVAL;
		plen = rtl_ni_be16(data + off + 4);
		ip_end = off + RTL_NI_IPV6_HLEN;
		if (gso && !plen && len > ip_end)
			payload_len = len - ip_end;
		else
			payload_len = plen;
		if (payload_len > len - ip_end)
			return -EINVAL;
		ip_end += payload_len;
		next = data[off + 6];
		l4_off = off + RTL_NI_IPV6_HLEN;

		while (next == RTL_NI_IPV6_EXT_HOP ||
		       next == RTL_NI_IPV6_EXT_ROUTE ||
		       next == RTL_NI_IPV6_EXT_DST ||
		       next == RTL_NI_IPV6_EXT_AH) {
			if (hdrs++ >= RTL_NI_IPV6_EXT_MAX ||
			    l4_off + 2 > ip_end || l4_off + 2 > head_len)
				return -EINVAL;
			if (next == RTL_NI_IPV6_EXT_AH)
				ext = (data[l4_off + 1] + 2) * 4;
			else
				ext = (data[l4_off + 1] + 1) * 8;
			if (l4_off + ext > ip_end || l4_off + ext > head_len)
				return -EINVAL;
			next = data[l4_off];
			l4_off += ext;
		}

		if (next == RTL_NI_IPPROTO_FRAG)
			return -EOPNOTSUPP;
		info->ipv6 = true;
		info->l3_off = off;
		info->ip_len = ip_end - off;
		info->ip_proto = next;
		l4_len = ip_end - l4_off;
		break;
	}

	default:
		return -EOPNOTSUPP;
	}

	switch (info->ip_proto) {
	case RTL_NI_IPPROTO_TCP:
		if (l4_len < RTL_NI_TCP_MIN_HLEN ||
		    head_len < l4_off + RTL_NI_TCP_MIN_HLEN)
			return -EINVAL;
		ihl = (data[l4_off + 12] >> 4) * 4;
		if (ihl < RTL_NI_TCP_MIN_HLEN || ihl > l4_len ||
		    head_len < l4_off + ihl)
			return -EINVAL;
		info->tcp = true;
		l4_len -= ihl;
		break;

	case RTL_NI_IPPROTO_UDP:
		if (l4_len < RTL_NI_UDP_HLEN ||
		    head_len < l4_off + RTL_NI_UDP_HLEN)
			return -EINVAL;
		plen = rtl_ni_be16(data + l4_off + 4);
		if (plen < RTL_NI_UDP_HLEN || plen > l4_len)
			return -EINVAL;
		info->udp = true;
		/* OEM leaves UDP alone when the checksum field is zero. */
		info->udp_csum_present = rtl_ni_be16(data + l4_off + 6) != 0;
		l4_len = plen - RTL_NI_UDP_HLEN;
		break;

	default:
		return -EOPNOTSUPP;
	}

	info->l4_off = l4_off;
	info->l4_len = l4_len;
	return 0;
}

int rtl_ni_tx_l4_parse(const u8 *data, unsigned int len,
		       struct rtl_ni_tx_l4info *info)
{
	return rtl_ni_tx_l4_parse_head(data, len, len, false, info);
}

/*
 * Internet checksum helpers for the UDP precompute the OEM performs before it
 * sets udp_en (RE-1 2.3).  The checksum is byte-order neutral, so this works
 * straight on the frame the DMA engine will read.
 */
static u32 rtl_ni_csum_add(const u8 *p, unsigned int len, u32 sum)
{
	while (len > 1) {
		sum += rtl_ni_be16(p);
		p += 2;
		len -= 2;
	}
	if (len)
		sum += (u32)p[0] << 8;
	return sum;
}

static u16 rtl_ni_csum_fold(u32 sum)
{
	while (sum >> 16)
		sum = (sum & RTL_NI_CSUM_FOLD_MASK) + (sum >> 16);
	return (u16)~sum;
}

/*
 * Complete the UDP checksum in the frame buffer.  The hardware parser has no
 * checksum-offset field, so the value written here is what goes on the wire;
 * the OEM does the same in ca_ni_get_lso_para0 before setting udp_en.
 */
static void rtl_ni_tx_udp_csum_fixup(u8 *frame,
				     const struct rtl_ni_tx_l4info *info)
{
	unsigned int udp_len = info->l4_len + RTL_NI_UDP_HLEN;
	u32 sum;
	u16 csum;

	if (info->ipv4) {
		/* src + dst, then proto and length as 16-bit words */
		sum = rtl_ni_csum_add(frame + info->l3_off + 12, 8, 0);
	} else {
		sum = rtl_ni_csum_add(frame + info->l3_off + 8, 32, 0);
		sum += (udp_len >> 16) & RTL_NI_CSUM_FOLD_MASK;
	}
	sum += udp_len & RTL_NI_CSUM_FOLD_MASK;
	sum += RTL_NI_IPPROTO_UDP;

	frame[info->l4_off + 6] = 0;
	frame[info->l4_off + 7] = 0;
	sum = rtl_ni_csum_add(frame + info->l4_off, udp_len, sum);
	csum = rtl_ni_csum_fold(sum);
	if (!csum)
		csum = RTL_NI_UDP_CSUM_ZERO; /* a computed zero is sent as all ones */
	frame[info->l4_off + 6] = (u8)(csum >> 8);
	frame[info->l4_off + 7] = (u8)csum;
}

/*
 * Decide lso_para0 for a potentially non-linear (SG) frame without touching
 * paged fragments.  For non-GSO UDP with a partial checksum, returns
 * -EOPNOTSUPP when the UDP payload is non-linear (caller falls back to
 * skb_checksum_help() safely) or fixes the UDP checksum in place when linear
 * and writable.
 *
 * Mirrors the OEM order (RE-1 section 6, S4 before S5): segmentation first,
 * then plain checksum offload.
 *
 * Returns 0 with *para0 set, -EOPNOTSUPP when this frame must not be offloaded
 * (or requires skb_checksum_help()), and -EINVAL when the request is invalid.
 */
static int rtl_ni_tx_offload_encode(const u8 *head, unsigned int head_len,
				    unsigned int total_len, bool writable,
				    u8 *linear_frame,
				    const struct rtl_ni_tx_offload *req,
				    u32 *para0)
{
	struct rtl_ni_tx_l4info info;
	unsigned int seg_mtu, seg_size;
	u32 bits, lenfix = 0;
	int ret;

	*para0 = 0;
	ret = rtl_ni_tx_l4_parse_head(head, head_len, total_len,
				      req->segment, &info);
	if (ret)
		return ret;

	/*
	 * OEM ca_ni_get_lso_para0 (ca-ne.ko @0xa58b0):
	 *  - set lenfix_en (bit 31) whenever the Ethernet frame carries tail
	 *    padding beyond L3 (such as 60-byte padded TCP ACK/FIN frames);
	 *  - always set segment_en (bit 25) with segment_size equal to the
	 *    total L2 frame length (l3_off + seg_mtu), not bare TCP MSS.
	 */
	if (total_len > info.l3_off + info.ip_len)
		lenfix = RTL_NI_LSO_PARA0_LENFIX_EN;

	if (req->segment) {
		unsigned int tcp_hlen;

		/* S5: IPv4/TCP first; IPv6 needs tso_v6. */
		if (!info.tcp)
			return -EOPNOTSUPP;
		if (!info.ipv4 && !(info.ipv6 && req->segment_ipv6))
			return -EOPNOTSUPP;
		if (!req->gso_size ||
		    req->gso_size > RTL_NI_HDR_A_PKT_SIZE_MAX)
			return -EINVAL;

		tcp_hlen = (head[info.l4_off + 12] >> 4) * 4;
		seg_mtu = (info.l4_off - info.l3_off) + tcp_hlen + req->gso_size;
		if (req->mtu && seg_mtu > req->mtu)
			seg_mtu = req->mtu;
		seg_size = info.l3_off + seg_mtu;
		if (seg_size > RTL_NI_HDR_A_PKT_SIZE_MAX)
			return -EINVAL;

		*para0 = FIELD_PREP(RTL_NI_LSO_PARA0_SEGMENT_SIZE, seg_size) |
			 RTL_NI_LSO_PARA0_SEGMENT_EN |
			 RTL_NI_LSO_PARA0_TCP_EN |
			 (info.ipv4 ? RTL_NI_LSO_PARA0_IPV4_EN :
				      RTL_NI_LSO_PARA0_IPV6_EN) |
			 lenfix;
		return 0;
	}

	if (!req->csum)
		return -EOPNOTSUPP;

	seg_mtu = req->mtu ? req->mtu : 1500U;
	if (info.ip_len > seg_mtu)
		seg_mtu = info.ip_len;
	seg_size = info.l3_off + seg_mtu;
	if (seg_size > RTL_NI_HDR_A_PKT_SIZE_MAX)
		seg_size = RTL_NI_HDR_A_PKT_SIZE_MAX;

	bits = FIELD_PREP(RTL_NI_LSO_PARA0_SEGMENT_SIZE, seg_size) |
	       RTL_NI_LSO_PARA0_SEGMENT_EN |
	       (info.ipv4 ? RTL_NI_LSO_PARA0_IPV4_EN :
			    RTL_NI_LSO_PARA0_IPV6_EN) |
	       lenfix;
	if (info.tcp) {
		*para0 = bits | RTL_NI_LSO_PARA0_TCP_EN;
		return 0;
	}
	if (!info.udp)
		return -EOPNOTSUPP;
	/* OEM leaves UDP alone when the checksum field is zero. */
	if (!info.udp_csum_present)
		return -EOPNOTSUPP;
	/* Non-linear or non-writable UDP delegates to skb_checksum_help(). */
	if (!writable)
		return -EOPNOTSUPP;
	if (linear_frame) {
		if (head_len < total_len)
			return -EOPNOTSUPP;
		rtl_ni_tx_udp_csum_fixup(linear_frame, &info);
	}
	*para0 = bits | RTL_NI_LSO_PARA0_UDP_EN;
	return 0;
}

int rtl_ni_tx_offload_prepare(u8 *frame, unsigned int len,
			      const struct rtl_ni_tx_offload *req, u32 *para0)
{
	return rtl_ni_tx_offload_encode(frame, len, len, true, frame,
					req, para0);
}

int rtl_ni_tx_offload_prepare_sg(const u8 *head, unsigned int head_len,
				 unsigned int total_len,
				 const struct rtl_ni_tx_offload *req,
				 u32 *para0)
{
	return rtl_ni_tx_offload_encode(head, head_len, total_len, false, NULL,
					req, para0);
}

/* END rtl-ni-tx-hdr */

static void __iomem *rtl_ni_dma_vp(struct rtl_ni_dma *dma,
				   const struct rtl_ni_dma_ring *ring)
{
	return dma->base + DMA_VP(ring->vp);
}

static void rtl_ni_tx_slot_unmap(struct device *dev, struct rtl_ni_tx_slot *slot)
{
	if (slot->map_type == RTL_NI_TX_MAP_SINGLE)
		dma_unmap_single(dev, slot->dma, slot->len, DMA_TO_DEVICE);
	else if (slot->map_type == RTL_NI_TX_MAP_PAGE)
		dma_unmap_page(dev, slot->dma, slot->len, DMA_TO_DEVICE);
	slot->map_type = RTL_NI_TX_MAP_NONE;
	slot->dma = 0;
	slot->len = 0;
	if (slot->skb) {
		dev_consume_skb_any(slot->skb);
		slot->skb = NULL;
	}
}

static inline u32 rtl_ni_dma_ace_flag(dma_addr_t addr, bool oam)
{
	if (oam)
		return 0;
	return (addr & BIT_ULL(31)) ? DMA_DESC_ACE_HIGH : DMA_DESC_ACE_LOW;
}

static void rtl_ni_dma_ring_drain(struct rtl_ni_dma *dma,
				  struct rtl_ni_dma_ring *ring)
{
	while (ring->tail != ring->head) {
		struct rtl_ni_tx_slot *slot = &ring->slots[ring->tail];

		if (slot->map_type == RTL_NI_TX_MAP_TSO) {
			ring->tso_in_flight--;
			slot->map_type = RTL_NI_TX_MAP_NONE;
		} else if (slot->map_type != RTL_NI_TX_MAP_NONE) {
			ring->zc_in_flight--;
		}
		if (slot->skb)
			ring->zc_skbs--;
		rtl_ni_tx_slot_unmap(dma->dev, slot);
		ring->tail = (ring->tail + 1) & RTL_NI_DMA_MASK;
	}
	ring->tso_head = 0;
	ring->tso_in_flight = 0;
	ring->zc_in_flight = 0;
	ring->zc_skbs = 0;
	ring->last_hw = 0;
	ring->stuck_ticks = 0;
	ring->stuck_long = false;
	ring->idle_drain_armed = false;
	ring->head = 0;
	ring->tail = 0;
	ring->stopped = false;
}

static void rtl_ni_dma_axi_reorder(struct rtl_ni_dma *dma)
{
	unsigned int i;

	if (!dma->axi)
		return;

	/*
	 * OEM aal_ni_init_tx_dma_lso() programs all five DMA_LSO AXI
	 * read-reorder channels (NE_AXI_REO + 0x1000..0x1200) to orig_id 15
	 * before enabling DMA_CTRL_RUN.
	 */
	for (i = 0; i < DMA_AXI_REO_CHANNELS; i++)
		writel(DMA_AXI_REO_ORIG_ID, dma->axi + i * DMA_AXI_REO_STRIDE);
	readl(dma->axi + (DMA_AXI_REO_CHANNELS - 1) * DMA_AXI_REO_STRIDE);
}

static void rtl_ni_dma_hw_reset(struct rtl_ni_dma *dma)
{
	void __iomem *base = dma->base;

	/*
	 * OEM ca_ni_dma_lso_reset() asserts BOTH DMA_CTRL_RESET (BIT 8) and
	 * DMA_AFT_CTRL_RESET (BIT 31).  Because DMA_AFT runs inline downstream
	 * of DMA_LSO (Padding by DMAAFT), pulsing only DMA_CTRL_RESET leaves a
	 * wedged AFT block stuck and freezes DMA_VP_READ at 0 permanently.
	 */
	writel(readl(base + DMA_CTRL) | DMA_CTRL_RESET, base + DMA_CTRL);
	writel(readl(base + DMA_AFT_CTRL) | DMA_AFT_CTRL_RESET,
	       base + DMA_AFT_CTRL);
	udelay(10);
	writel(readl(base + DMA_CTRL) & ~(DMA_CTRL_RESET | DMA_CTRL_ENABLE),
	       base + DMA_CTRL);
	writel(readl(base + DMA_AFT_CTRL) & ~DMA_AFT_CTRL_RESET,
	       base + DMA_AFT_CTRL);
	readl(base + DMA_AFT_CTRL);
}

u32 rtl_ni_dma_debug0(struct rtl_ni_dma *dma)
{
	return readl(dma->base + DMA_LSO_DEBUG0);
}

bool rtl_ni_dma_is_stuck(struct rtl_ni_dma *dma)
{
	u32 dbg0 = rtl_ni_dma_debug0(dma);

	return FIELD_GET(DMA_LSO_DEBUG0_FSM_MASK, dbg0) ==
	       DMA_LSO_DEBUG0_FSM_STUCK;
}

void rtl_ni_dma_dump_debug(struct rtl_ni_dma *dma)
{
	void __iomem *base = dma->base;
	void __iomem *vp9 = base + DMA_VP(RTL_NI_WIFI_VP_FIRST);
	void __iomem *vp10 = base + DMA_VP(RTL_NI_WIFI_VP_FIRST + 1);

	dev_warn_ratelimited(dma->dev,
			     "DMA_LSO: ctrl=%08x aft=%08x dbg=%08x/%08x/%08x des=%08x/%08x para=%08x/%08x sel=%08x ss=%08x\n",
			     readl(base + DMA_CTRL),
			     readl(base + DMA_AFT_CTRL),
			     readl(base + DMA_LSO_DEBUG0),
			     readl(base + DMA_LSO_DEBUG1),
			     readl(base + DMA_LSO_DEBUG2),
			     readl(base + DMA_LSO_TX_DES_WORD0),
			     readl(base + DMA_LSO_TX_DES_WORD1),
			     readl(base + DMA_LSO_PARA_WORD0),
			     readl(base + DMA_LSO_PARA_WORD1),
			     readl(base + DMA_AXI_USER_SELECT),
			     readl(base + DMA_SS_CTRL));
	dev_warn_ratelimited(dma->dev,
			     "DMA_LSO Wi-Fi VPs: vp9(en=%02x w=%u r=%u) vp10(en=%02x w=%u r=%u)\n",
			     readl(vp9 + DMA_VP_ENABLE),
			     readl(vp9 + DMA_VP_WRITE) &
			     (RTL_NI_WIFI_UPLINK_ENTRIES - 1),
			     readl(vp9 + DMA_VP_READ) &
			     (RTL_NI_WIFI_UPLINK_ENTRIES - 1),
			     readl(vp10 + DMA_VP_ENABLE),
			     readl(vp10 + DMA_VP_WRITE) &
			     (RTL_NI_WIFI_UPLINK_ENTRIES - 1),
			     readl(vp10 + DMA_VP_READ) &
			     (RTL_NI_WIFI_UPLINK_ENTRIES - 1));
}

static void rtl_ni_dma_free_bufs(void *data)
{
	struct rtl_ni_dma *dma = data;
	unsigned int i, j;

	for (i = 0; i < RTL_NI_TX_RINGS; i++) {
		struct rtl_ni_dma_ring *ring = &dma->rings[i];

		if (ring->bufs) {
			dma_free_noncoherent(dma->dev, DMA_BUF_RING_SIZE,
					     ring->bufs, ring->bufs_dma,
					     DMA_TO_DEVICE);
			ring->bufs = NULL;
			ring->bufs_dma = 0;
		}
		for (j = 0; j < RTL_NI_TSO_SLOTS; j++) {
			if (!ring->tso_bufs[j])
				continue;
			dma_free_noncoherent(dma->dev, RTL_NI_TSO_BUF_SIZE,
					     ring->tso_bufs[j],
					     ring->tso_dma[j], DMA_TO_DEVICE);
			ring->tso_bufs[j] = NULL;
			ring->tso_dma[j] = 0;
		}
	}
}

int rtl_ni_dma_alloc(struct rtl9617c_ni *ni)
{
	struct rtl_ni_dma *dma = &ni->dma;
	unsigned int i, j;
	int ret;

	dma->dev = ni->dev;
	dma->num_rings = RTL_NI_TX_RINGS;

	ret = devm_add_action_or_reset(ni->dev, rtl_ni_dma_free_bufs, dma);
	if (ret)
		return ret;

	for (i = 0; i < RTL_NI_TX_RINGS; i++) {
		struct rtl_ni_dma_ring *ring = &dma->rings[i];

		spin_lock_init(&ring->lock);
		ring->id = i;
		ring->vp = rtl_ni_dma_vps[i];

		ring->desc = dmam_alloc_coherent(ni->dev, DMA_DESC_RING_SIZE,
						 &ring->desc_dma, GFP_KERNEL);
		ring->hdrs = dmam_alloc_coherent(ni->dev, DMA_HDR_RING_SIZE,
						 &ring->hdrs_dma, GFP_KERNEL);
		/*
		 * Allocate TX bounce and single-descriptor TSO buffers as
		 * cacheable non-coherent RAM rather than uncached MT_NORMAL_NC
		 * coherent memory, and explicitly flush each active payload
		 * range with dma_sync_single_for_device() before doorbell.
		 */
		ring->bufs = dma_alloc_noncoherent(ni->dev, DMA_BUF_RING_SIZE,
						   &ring->bufs_dma,
						   DMA_TO_DEVICE, GFP_KERNEL);
		ring->slots = devm_kcalloc(ni->dev, RTL_NI_DMA_ENTRIES,
					   sizeof(*ring->slots), GFP_KERNEL);
		if (!ring->desc || !ring->hdrs || !ring->bufs || !ring->slots ||
		    upper_32_bits(ring->desc_dma) ||
		    upper_32_bits(ring->hdrs_dma) ||
		    upper_32_bits(ring->bufs_dma))
			return -ENOMEM;

		for (j = 0; j < RTL_NI_TSO_SLOTS; j++) {
			ring->tso_bufs[j] =
				dma_alloc_noncoherent(ni->dev,
						      RTL_NI_TSO_BUF_SIZE,
						      &ring->tso_dma[j],
						      DMA_TO_DEVICE,
						      GFP_KERNEL);
			if (!ring->tso_bufs[j] ||
			    upper_32_bits(ring->tso_dma[j]))
				return -ENOMEM;
		}
	}
	return 0;
}

static int rtl_ni_dma_ring_start(struct rtl_ni_dma *dma,
				 struct rtl_ni_dma_ring *ring)
{
	void __iomem *vp = rtl_ni_dma_vp(dma, ring);
	u32 val;
	int ret;

	writel(0, vp + DMA_VP_ENABLE);
	writel(0, vp + DMA_VP_IRQ_ENABLE);
	writel(0, vp + DMA_VP_WRITE);

	memset(ring->desc, 0, DMA_DESC_RING_SIZE);
	memset(ring->hdrs, 0, DMA_HDR_RING_SIZE);
	memset(ring->bufs, 0, DMA_BUF_RING_SIZE);
	memset(ring->slots, 0, RTL_NI_DMA_ENTRIES * sizeof(*ring->slots));
	ring->head = 0;
	ring->tail = 0;
	ring->tso_head = 0;
	ring->tso_in_flight = 0;
	ring->zc_in_flight = 0;
	ring->zc_skbs = 0;
	ring->last_hw = 0;
	ring->stuck_ticks = 0;
	ring->stuck_long = false;
	ring->idle_drain_armed = false;
	ring->stopped = false;

	writel(lower_32_bits(ring->desc_dma) | RTL_NI_DMA_ORDER,
	       vp + DMA_VP_BASE_LOW);
	writel(DMA_VP_BASE_HIGH_INIT, vp + DMA_VP_BASE_HIGH);
	writel(DMA_VP_BASE_ACCESS_BUSY | DMA_VP_BASE_ACCESS_WRITE,
	       vp + DMA_VP_BASE_ACCESS);
	ret = readl_poll_timeout_atomic(vp + DMA_VP_BASE_ACCESS, val,
					!(val & DMA_VP_BASE_ACCESS_BUSY), 1,
					100000);
	if (ret)
		return ret;
	writel(FIELD_PREP(DMA_VP_HEADER_A_LDPID, RTL_NI_CPU_PORT) |
	       DMA_VP_HEADER_A_FEBYPASS, vp + DMA_VP_HEADER_A);
	writel(DMA_VP_ENABLE_ALL, vp + DMA_VP_ENABLE);
	return 0;
}

int rtl_ni_dma_start(struct rtl_ni_dma *dma)
{
	void __iomem *base = dma->base;
	u32 ss_mask = 0;
	unsigned int i;
	u32 val;
	int ret;

	rtl_ni_dma_hw_reset(dma);

	for (i = 0; i < dma->num_rings; i++) {
		ret = rtl_ni_dma_ring_start(dma, &dma->rings[i]);
		if (ret)
			return ret;
		ss_mask |= BIT(dma->rings[i].vp);
	}

	/*
	 * Route all ARM VPs through ACE Pattern 1 and enable global ACE mirror.
	 * Keep Pattern 0 non-snooping (0) for PE0-owned Wi-Fi uplink VPs 9/10.
	 */
	writel(DMA_AXI_USER_SELECT_ALL_PAT1, base + DMA_AXI_USER_SELECT);
	writel(0, base + DMA_AXI_USER_PATTERN0);
	writel(DMA_AXI_USER_PATTERN1_INIT, base + DMA_AXI_USER_PATTERN1);
	writel(DMA_AXI_USER_PATTERN1_INIT, base + DMA_AXI_USER_PATTERN2);
	writel(DMA_AXI_USER_PATTERN1_INIT, base + DMA_AXI_USER_PATTERN3);
	val = readl(base + DMA_GLB_CCI_MAP);
	writel((val & ~0xffU) | DMA_GLB_CCI_MAP_INIT,
	       base + DMA_GLB_CCI_MAP);
	val = readl(base + DMA_AXI_CONFIG);
	writel((val & ~DMA_AXI_CONFIG_MASK) | DMA_AXI_CONFIG_INIT,
	       base + DMA_AXI_CONFIG);
	rtl_ni_dma_axi_reorder(dma);
	writel(readl(base + DMA_SS_CTRL) | DMA_SS_CTRL_EN | ss_mask,
	       base + DMA_SS_CTRL);
	writel(DMA_AFT_CTRL_INIT, base + DMA_AFT_CTRL);
	writel(DMA_CTRL_RUN, base + DMA_CTRL);
	return 0;
}

void rtl_ni_dma_stop(struct rtl_ni_dma *dma)
{
	void __iomem *base = dma->base;
	bool stuck = rtl_ni_dma_is_stuck(dma);
	unsigned int i;

	/*
	 * Wait briefly for each enabled VP to retire already-submitted
	 * descriptors (ring locks are held, so no new TX can enqueue) before
	 * disabling VPs and pulsing DMA_CTRL_RESET + DMA_AFT_CTRL_RESET.
	 * Skip the busy-wait if DMA_LSO is already wedged in stuck FSM state.
	 */
	if (!stuck) {
		for (i = 0; i < dma->num_rings; i++) {
			void __iomem *vp = rtl_ni_dma_vp(dma, &dma->rings[i]);
			u32 target, hw;

			if (!(readl(vp + DMA_VP_ENABLE) & DMA_VP_ENABLE_EN))
				continue;
			target = readl(vp + DMA_VP_WRITE) & RTL_NI_DMA_MASK;
			readl_poll_timeout_atomic(vp + DMA_VP_READ, hw,
						  (hw & RTL_NI_DMA_MASK) == target,
						  10, 2000);
		}
	}

	/* Disable every VP (ARM, PE offload, and WFO) before global reset. */
	for (i = 0; i < DMA_VP_COUNT; i++)
		writel(0, base + DMA_VP(i) + DMA_VP_ENABLE);
	udelay(20);
	writel(readl(base + DMA_CTRL) & ~DMA_CTRL_ENABLE, base + DMA_CTRL);
	rtl_ni_dma_hw_reset(dma);

	for (i = 0; i < dma->num_rings; i++)
		rtl_ni_dma_ring_drain(dma, &dma->rings[i]);
}

static void rtl_ni_dma_ring_reclaim_hw(struct rtl_ni_dma *dma,
				       struct rtl_ni_dma_ring *ring,
				       unsigned int hw, unsigned int guard)
{
	while (((hw - ring->tail) & RTL_NI_DMA_MASK) > guard) {
		struct rtl_ni_tx_slot *slot = &ring->slots[ring->tail];

		if (slot->map_type == RTL_NI_TX_MAP_TSO) {
			ring->tso_in_flight--;
			slot->map_type = RTL_NI_TX_MAP_NONE;
		} else if (slot->map_type != RTL_NI_TX_MAP_NONE) {
			ring->zc_in_flight--;
		}
		if (slot->skb)
			ring->zc_skbs--;
		rtl_ni_tx_slot_unmap(dma->dev, slot);
		ring->tail = (ring->tail + 1) & RTL_NI_DMA_MASK;
	}
}

void rtl_ni_dma_ring_reclaim(struct rtl_ni_dma *dma,
			     struct rtl_ni_dma_ring *ring)
{
	unsigned int hw = readl(rtl_ni_dma_vp(dma, ring) + DMA_VP_READ) &
			  RTL_NI_DMA_MASK;

	rtl_ni_dma_ring_reclaim_hw(dma, ring, hw, RTL_NI_DMA_GUARD);
}

unsigned int rtl_ni_dma_ring_hw_read(struct rtl_ni_dma *dma,
				     const struct rtl_ni_dma_ring *ring)
{
	return readl(rtl_ni_dma_vp(dma, ring) + DMA_VP_READ) &
	       RTL_NI_DMA_MASK;
}

bool rtl_ni_dma_ring_reclaim_timer(struct rtl_ni_dma *dma,
				   struct rtl_ni_dma_ring *ring)
{
	unsigned int hw = readl(rtl_ni_dma_vp(dma, ring) + DMA_VP_READ) &
			  RTL_NI_DMA_MASK;

	rtl_ni_dma_ring_reclaim_hw(dma, ring, hw, RTL_NI_DMA_GUARD);
	if (!ring->zc_skbs) {
		ring->idle_drain_armed = false;
		return false;
	}

	/*
	 * DMA_VP_READ advances on descriptor fetch, so the fast path retains
	 * RTL_NI_DMA_GUARD trailing descriptors.  Once the ring is idle
	 * (hw == ring->head), wait one full timer tick (1 ms) with no new TX
	 * submissions before draining the remaining <= RTL_NI_DMA_GUARD slots
	 * so the final zero-copy skbs are freed and rtl_ni_timer stops instead
	 * of spinning indefinitely at 1 kHz.
	 */
	if (hw != ring->head) {
		ring->idle_drain_armed = false;
		return true;
	}

	if (!ring->idle_drain_armed) {
		ring->idle_drain_armed = true;
		return true;
	}

	rtl_ni_dma_ring_reclaim_hw(dma, ring, hw, 0);
	ring->idle_drain_armed = false;
	return ring->zc_skbs != 0;
}

bool rtl_ni_dma_ring_avail(const struct rtl_ni_dma_ring *ring,
			   unsigned int needed)
{
	unsigned int free = (ring->tail - ring->head - 1) & RTL_NI_DMA_MASK;

	return free >= needed + RTL_NI_DMA_GUARD;
}

static int rtl_ni_dma_ring_xmit_sg(struct rtl_ni_dma *dma,
				   struct rtl_ni_dma_ring *ring,
				   struct sk_buff *skb,
				   const struct rtl9617c_ni_frame *frame,
				   unsigned int mtu, u32 lso_para0)
{
	unsigned int nr_frags = skb_shinfo(skb)->nr_frags;
	unsigned int head_len = skb_headlen(skb);
	dma_addr_t seg_dma[MAX_SKB_FRAGS + 1];
	u32 seg_len[MAX_SKB_FRAGS + 1];
	u8 seg_type[MAX_SKB_FRAGS + 1];
	struct rtl_ni_tx_hdr hdr;
	unsigned int nr_segs = 0, needed;
	unsigned int idx, i;
	int split_seg = -1;
	int err = -EFAULT;
	void *hdr_buf;

	BUILD_BUG_ON(MAX_SKB_FRAGS + 2 > RTL_NI_TX_MAX_FRAGS);

	if (head_len > 0) {
		dma_addr_t addr = dma_map_single(dma->dev, skb->data, head_len,
						 DMA_TO_DEVICE);

		if (dma_mapping_error(dma->dev, addr) || upper_32_bits(addr)) {
			if (!dma_mapping_error(dma->dev, addr))
				dma_unmap_single(dma->dev, addr, head_len,
						 DMA_TO_DEVICE);
			return -EFAULT;
		}
		seg_dma[nr_segs] = addr;
		seg_len[nr_segs] = head_len;
		seg_type[nr_segs] = RTL_NI_TX_MAP_SINGLE;
		nr_segs++;
	}

	for (i = 0; i < nr_frags; i++) {
		const skb_frag_t *frag = &skb_shinfo(skb)->frags[i];
		unsigned int flen = skb_frag_size(frag);
		dma_addr_t addr;

		if (!flen)
			continue;
		if (nr_segs >= ARRAY_SIZE(seg_dma)) {
			i = nr_segs;
			err = -EMSGSIZE;
			goto err_unmap;
		}
		addr = skb_frag_dma_map(dma->dev, frag, 0, flen, DMA_TO_DEVICE);
		if (dma_mapping_error(dma->dev, addr) || upper_32_bits(addr)) {
			if (!dma_mapping_error(dma->dev, addr))
				dma_unmap_page(dma->dev, addr, flen,
					       DMA_TO_DEVICE);
			i = nr_segs;
			goto err_unmap;
		}
		seg_dma[nr_segs] = addr;
		seg_len[nr_segs] = flen;
		seg_type[nr_segs] = RTL_NI_TX_MAP_PAGE;
		nr_segs++;
	}

	if (!nr_segs)
		return -EINVAL;

	/*
	 * Taurus DMA_LSO multi-descriptor silicon erratum workaround (OEM
	 * ca-ne.ko __ca_ni_start_xmit_by_specific_vp if_seperate_first_data):
	 * a multi-descriptor chain whose ending write pointer lands on 7 mod 8
	 * corrupts/interleaves DMA_LSO packet boundaries across VPs and can
	 * wedge the engine mid-descriptor.  Split the first >12 B data segment
	 * into 12 B + remainder so new_head lands on 0 mod 8 instead of 7.
	 */
	idx = ring->head;
	needed = 1 + nr_segs;
	if (((idx + needed) & 7U) == 7U) {
		for (i = 0; i < nr_segs; i++) {
			if (seg_len[i] > 12U) {
				split_seg = i;
				needed++;
				break;
			}
		}
		if (split_seg < 0) {
			i = nr_segs;
			err = -EOPNOTSUPP;
			goto err_unmap;
		}
	}

	/* Re-check ring space against exact descriptor chain length. */
	rtl_ni_dma_ring_reclaim(dma, ring);
	if (!rtl_ni_dma_ring_avail(ring, needed)) {
		i = nr_segs;
		err = -ENOSPC;
		goto err_unmap;
	}

	hdr_buf = ring->hdrs + idx * RTL_NI_DMA_HDR_LEN;
	memset(hdr_buf, 0, RTL_NI_DMA_HDR_LEN);
	rtl_ni_tx_hdr_build(&hdr, frame, skb->len,
			    hdr_a_full || lso_para0 != 0);
	hdr.lso_para0 = lso_para0;
	rtl_ni_tx_hdr_write(hdr_buf, &hdr, hdr_layout_oem);

	/* Descriptor 0: 16-byte buffer header (SOF | HP0, no EOF). */
	ring->desc[idx].addr = cpu_to_le32(lower_32_bits(ring->hdrs_dma +
							 idx * RTL_NI_DMA_HDR_LEN));
	ring->desc[idx].ctrl = cpu_to_le32(rtl_ni_dma_desc_ctrl(RTL_NI_DMA_HDR_LEN,
								true, false, true,
								false));
	ring->slots[idx].skb = NULL;
	ring->slots[idx].dma = 0;
	ring->slots[idx].len = 0;
	ring->slots[idx].map_type = RTL_NI_TX_MAP_NONE;
	idx = (idx + 1) & RTL_NI_DMA_MASK;

	/* Descriptors 1..nr_segs (+ optional 12 B split): EOF on last. */
	for (i = 0; i < nr_segs; i++) {
		bool is_last = (i == nr_segs - 1);
		struct rtl_ni_tx_slot *slot;

		if ((int)i == split_seg) {
			ring->desc[idx].addr = cpu_to_le32(lower_32_bits(seg_dma[i]));
			ring->desc[idx].ctrl = cpu_to_le32(rtl_ni_dma_desc_ctrl(12U,
										false, false,
										false, false));
			ring->slots[idx].skb = NULL;
			ring->slots[idx].dma = 0;
			ring->slots[idx].len = 0;
			ring->slots[idx].map_type = RTL_NI_TX_MAP_NONE;
			idx = (idx + 1) & RTL_NI_DMA_MASK;

			ring->desc[idx].addr = cpu_to_le32(lower_32_bits(seg_dma[i] + 12U));
			ring->desc[idx].ctrl = cpu_to_le32(rtl_ni_dma_desc_ctrl(seg_len[i] - 12U,
										false, is_last,
										false, false));
		} else {
			ring->desc[idx].addr = cpu_to_le32(lower_32_bits(seg_dma[i]));
			ring->desc[idx].ctrl = cpu_to_le32(rtl_ni_dma_desc_ctrl(seg_len[i],
										false, is_last,
										false, false));
		}
		slot = &ring->slots[idx];
		slot->skb = is_last ? skb : NULL;
		slot->dma = seg_dma[i];
		slot->len = seg_len[i];
		slot->map_type = seg_type[i];
		ring->zc_in_flight++;
		idx = (idx + 1) & RTL_NI_DMA_MASK;
	}
	ring->zc_skbs++;
	ring->idle_drain_armed = false;

	dma_wmb();
	ring->head = idx;
	writel(ring->head, rtl_ni_dma_vp(dma, ring) + DMA_VP_WRITE);
	return 0;

err_unmap:
	while (i--) {
		if (seg_type[i] == RTL_NI_TX_MAP_SINGLE)
			dma_unmap_single(dma->dev, seg_dma[i], seg_len[i],
					 DMA_TO_DEVICE);
		else if (seg_type[i] == RTL_NI_TX_MAP_PAGE)
			dma_unmap_page(dma->dev, seg_dma[i], seg_len[i],
				       DMA_TO_DEVICE);
	}
	return err;
}

/*
 * Perform any skb mutation that may allocate or free skb fragments
 * (skb_linearize / skb_checksum_help) BEFORE acquiring ring->lock with IRQs
 * disabled, so __local_bh_enable_ip() and page_pool/conntrack destructors
 * never execute under hard-IRQ-disabled spinlock.
 */
int rtl_ni_dma_prepare_skb(struct sk_buff *skb,
			   const struct rtl9617c_ni_frame *frame,
			   unsigned int mtu, u32 *lso_para0)
{
	unsigned int prefix = frame->prefix_length;
	bool gso = skb_is_gso(skb);
	bool allow_sg = !frame->raw_payload && !prefix &&
			skb->len >= DMA_MIN_FRAME && READ_ONCE(rtl_ni_tx_sg);
	unsigned int max_len = allow_sg ? RTL_NI_TX_GSO_MAX_SG :
			       (gso ? rtl_ni_tx_gso_max() :
				(RTL_NI_DMA_BUF_SIZE - RTL_NI_DMA_HDR_LEN));
	unsigned int len;

	*lso_para0 = 0;

	if (unlikely(skb_has_frag_list(skb))) {
		if (gso || skb_linearize(skb))
			return -EMSGSIZE;
	}

	len = frame->raw_payload ? skb->len : max(skb->len, DMA_MIN_FRAME);
	len += prefix;
	if (len > max_len)
		return -EMSGSIZE;

	if (!frame->raw_payload && !prefix &&
	    (skb->ip_summed == CHECKSUM_PARTIAL || gso)) {
		const struct rtl_ni_tx_offload req = {
			.csum = rtl_ni_tx_csum || rtl_ni_tso,
			.segment = gso,
			.segment_ipv6 = rtl_ni_tso_v6,
			.gso_size = gso ? skb_shinfo(skb)->gso_size : 0,
			.mtu = mtu,
		};
		int err;

		err = rtl_ni_tx_offload_prepare_sg(skb->data, skb_headlen(skb),
						   len, &req, lso_para0);
		if (unlikely(err == -EINVAL && skb_is_nonlinear(skb))) {
			if (skb_linearize(skb))
				return -EMSGSIZE;
			err = rtl_ni_tx_offload_prepare_sg(skb->data,
							   skb_headlen(skb),
							   len, &req,
							   lso_para0);
		}
		if (err) {
			*lso_para0 = 0;
			if (gso)
				return -EOPNOTSUPP;
			if (skb_checksum_help(skb))
				return -EFAULT;
		}
	}

	return 0;
}

int rtl_ni_dma_ring_xmit(struct rtl_ni_dma *dma, struct rtl_ni_dma_ring *ring,
			 struct sk_buff *skb,
			 const struct rtl9617c_ni_frame *frame,
			 unsigned int mtu, u32 lso_para0,
			 bool *consumed, bool *used_sg)
{
	unsigned int prefix = frame->prefix_length;
	bool gso = skb_is_gso(skb);
	bool allow_sg = !frame->raw_payload && !prefix &&
			skb->len >= DMA_MIN_FRAME && READ_ONCE(rtl_ni_tx_sg);
	bool use_sg = allow_sg &&
		      (skb_is_nonlinear(skb) || skb->len > RTL_NI_TX_COPYBREAK ||
		       ((((ring->head + 1) & 7U) == 7U) &&
			skb->ip_summed != CHECKSUM_PARTIAL && !gso));
	unsigned int max_len = allow_sg ? RTL_NI_TX_GSO_MAX_SG :
			       (gso ? rtl_ni_tx_gso_max() :
				(RTL_NI_DMA_BUF_SIZE - RTL_NI_DMA_HDR_LEN));
	struct rtl_ni_tx_hdr hdr;
	unsigned int len, total_len;
	dma_addr_t buf_dma;
	bool use_tso;
	int ret;
	void *buf;

	*consumed = false;
	*used_sg = false;

	if (unlikely(skb_has_frag_list(skb)))
		return -EMSGSIZE;

	len = frame->raw_payload ? skb->len : max(skb->len, DMA_MIN_FRAME);
	len += prefix;
	if (len > max_len)
		return -EMSGSIZE;

	if (use_sg) {
		unsigned int nr_frags = skb_shinfo(skb)->nr_frags;
		unsigned int needed = 1 + (skb_headlen(skb) > 0 ? 1 : 0) +
				      nr_frags + 1;

		rtl_ni_dma_ring_reclaim(dma, ring);
		if (!rtl_ni_dma_ring_avail(ring, needed))
			return -ENOSPC;

		ret = rtl_ni_dma_ring_xmit_sg(dma, ring, skb, frame, mtu,
					      lso_para0);
		if (!ret) {
			*consumed = true;
			*used_sg = true;
		}
		return ret;
	}

	total_len = len + RTL_NI_DMA_HDR_LEN;
	use_tso = total_len > RTL_NI_DMA_BUF_SIZE;
	if (unlikely(use_tso && total_len > RTL_NI_TSO_BUF_SIZE))
		return -EMSGSIZE;

	if (!rtl_ni_dma_ring_avail(ring, 1) ||
	    (use_tso && !rtl_ni_dma_ring_tso_avail(ring)) ||
	    unlikely(ring->zc_skbs >= 32))
		rtl_ni_dma_ring_reclaim(dma, ring);
	if (!rtl_ni_dma_ring_avail(ring, 1) ||
	    (use_tso && !rtl_ni_dma_ring_tso_avail(ring)))
		return -ENOSPC;

	if (use_tso) {
		unsigned int tso_idx = ring->tso_head & RTL_NI_TSO_MASK;

		buf = ring->tso_bufs[tso_idx];
		buf_dma = ring->tso_dma[tso_idx];
	} else {
		unsigned int offset = ring->head * RTL_NI_DMA_BUF_SIZE;

		buf = ring->bufs + offset;
		buf_dma = ring->bufs_dma + offset;
	}

	if (unlikely(!hdr_layout_oem))
		memset(buf, 0, RTL_NI_DMA_HDR_LEN);
	if (unlikely(prefix))
		memcpy(buf + RTL_NI_DMA_HDR_LEN, frame->prefix, prefix);
	if (!skb_is_nonlinear(skb))
		memcpy(buf + RTL_NI_DMA_HDR_LEN + prefix, skb->data, skb->len);
	else
		skb_copy_bits(skb, 0, buf + RTL_NI_DMA_HDR_LEN + prefix,
			      skb->len);
	if (unlikely(len > prefix + skb->len))
		memset(buf + RTL_NI_DMA_HDR_LEN + prefix + skb->len, 0,
		       len - prefix - skb->len);

	/* An offloaded frame always carries an authoritative pkt_size. */
	rtl_ni_tx_hdr_build(&hdr, frame, len, hdr_a_full || lso_para0 != 0);
	hdr.lso_para0 = lso_para0;
	rtl_ni_tx_hdr_write(buf, &hdr, hdr_layout_oem);

	if (likely(!READ_ONCE(rtl_ni_ace_tx)) || frame->oam)
		dma_sync_single_for_device(dma->dev, buf_dma, total_len,
					   DMA_TO_DEVICE);

	ring->slots[ring->head].skb = NULL;
	ring->slots[ring->head].map_type = use_tso ? RTL_NI_TX_MAP_TSO :
						     RTL_NI_TX_MAP_NONE;
	if (use_tso) {
		ring->tso_head++;
		ring->tso_in_flight++;
	}
	ring->desc[ring->head].addr = cpu_to_le32(lower_32_bits(buf_dma));
	ring->desc[ring->head].ctrl = cpu_to_le32(DMA_DESC_CTRL |
						  rtl_ni_dma_ace_flag(buf_dma,
								      frame->oam) |
						  (total_len <<
						   DMA_DESC_LEN_SHIFT));
	ring->idle_drain_armed = false;
	dma_wmb();
	ring->head = (ring->head + 1) & RTL_NI_DMA_MASK;
	writel(ring->head, rtl_ni_dma_vp(dma, ring) + DMA_VP_WRITE);
	return 0;
}

int rtl_ni_dma_wifi_xmit(struct rtl_ni_dma *dma, struct sk_buff *skb,
			 unsigned int id)
{
	struct rtl_ni_dma_ring *ring = &dma->rings[0];
	unsigned int len = max(skb->len, DMA_MIN_FRAME);
	unsigned int offset;
	unsigned long flags;
	void *buf;

	if (!id || id > RTL_NI_WIFI_IDS || skb->len < ETH_HLEN ||
	    len > RTL_NI_DMA_BUF_SIZE)
		return -EINVAL;
	if (skb_is_gso(skb) || skb_vlan_tag_present(skb) ||
	    skb->ip_summed == CHECKSUM_PARTIAL)
		return -EOPNOTSUPP;

	spin_lock_irqsave(&ring->lock, flags);
	if (!rtl_ni_dma_ring_avail(ring, 1))
		rtl_ni_dma_ring_reclaim(dma, ring);
	if (!rtl_ni_dma_ring_avail(ring, 1)) {
		spin_unlock_irqrestore(&ring->lock, flags);
		return -ENOSPC;
	}

	offset = ring->head * RTL_NI_DMA_BUF_SIZE;
	buf = ring->bufs + offset;
	if (skb_copy_bits(skb, 0, buf, skb->len)) {
		spin_unlock_irqrestore(&ring->lock, flags);
		return -EFAULT;
	}
	if (unlikely(len > skb->len))
		memset(buf + skb->len, 0, len - skb->len);

	dma_sync_single_for_device(dma->dev, ring->bufs_dma + offset, len,
				   DMA_TO_DEVICE);

	ring->slots[ring->head].skb = NULL;
	ring->slots[ring->head].map_type = RTL_NI_TX_MAP_NONE;
	ring->desc[ring->head].addr = cpu_to_le32(lower_32_bits(ring->bufs_dma +
								offset));
	ring->desc[ring->head].ctrl = cpu_to_le32(rtl_wifi_lookup_control(id, len));
	ring->idle_drain_armed = false;
	dma_wmb();
	ring->head = (ring->head + 1) & RTL_NI_DMA_MASK;
	writel(ring->head, rtl_ni_dma_vp(dma, ring) + DMA_VP_WRITE);
	spin_unlock_irqrestore(&ring->lock, flags);

	dev_consume_skb_any(skb);
	return 0;
}

int rtl_ni_dma_vp_drain_wait(struct rtl_ni_dma *dma)
{
	struct rtl_ni_dma_ring *ring = &dma->rings[0];
	unsigned int target;
	unsigned long flags;
	u32 hw;

	spin_lock_irqsave(&ring->lock, flags);
	target = ring->head;
	spin_unlock_irqrestore(&ring->lock, flags);

	return readl_poll_timeout_atomic(rtl_ni_dma_vp(dma, ring) + DMA_VP_READ,
					 hw,
					 (hw & RTL_NI_DMA_MASK) == target,
					 1, 100000);
}

u32 rtl_ni_dma_wifi_vp_reg_read(struct rtl9617c_ni *ni, unsigned int vp)
{
	return readl(ni->dma.base + DMA_VP(vp) + DMA_VP_READ) & GENMASK(15, 0);
}

int rtl_ni_dma_wifi_vp_start(struct rtl_ni_dma *dma, unsigned int vp,
			     dma_addr_t uplink_dma, unsigned int order,
			     void __iomem **vp_regs)
{
	void __iomem *base = dma->base;
	void __iomem *reg = base + DMA_VP(vp);
	u32 val;
	int ret;

	writel(0, reg + DMA_VP_ENABLE);
	writel(0, reg + DMA_VP_IRQ_ENABLE);
	writel(DMA_VP_BASE_HIGH_INIT, reg + DMA_VP_BASE_HIGH);
	writel(lower_32_bits(uplink_dma) | order, reg + DMA_VP_BASE_LOW);
	writel(DMA_VP_BASE_ACCESS_BUSY | DMA_VP_BASE_ACCESS_WRITE,
	       reg + DMA_VP_BASE_ACCESS);
	ret = readl_poll_timeout_atomic(reg + DMA_VP_BASE_ACCESS, val,
					!(val & DMA_VP_BASE_ACCESS_BUSY), 1,
					100000);
	if (ret)
		return ret;
	writel(0, reg + DMA_VP_HEADER_A);
	/*
	 * Taurus DMA_LSO VP_READ only resets to 0 on global DMA_CTRL_RESET.
	 * Sync VP_WRITE to the live VP_READ cursor before enabling the VP so
	 * DMA_LSO cannot fetch zeroed descriptors and wedge all VPs.
	 */
	val = readl(reg + DMA_VP_READ) & ((1U << order) - 1);
	writel(val, reg + DMA_VP_WRITE);
	readl(reg + DMA_VP_WRITE);
	val = readl(base + DMA_AXI_USER_SELECT);
	val &= ~DMA_AXI_USER_SEL_MASK(vp);
	writel(val, base + DMA_AXI_USER_SELECT);
	writel(DMA_VP_ENABLE_EN, reg + DMA_VP_ENABLE);
	*vp_regs = reg;
	return 0;
}

void rtl_ni_dma_wifi_vp_stop(struct rtl_ni_dma *dma, unsigned int vp)
{
	void __iomem *base = dma->base;
	void __iomem *reg = base + DMA_VP(vp);
	u32 target, hw, val;

	/* Drain descriptors PE0 already submitted before disabling VP, then
	 * allow the last two prefetched payload reads to retire before the
	 * uplink descriptor ring and RX buffers are freed.
	 */
	if (readl(reg + DMA_VP_ENABLE) & DMA_VP_ENABLE_EN) {
		target = readl(reg + DMA_VP_WRITE) &
			 (RTL_NI_WIFI_UPLINK_ENTRIES - 1);
		readl_poll_timeout(reg + DMA_VP_READ, hw,
				   (hw & (RTL_NI_WIFI_UPLINK_ENTRIES - 1)) == target,
				   10, 100000);
		usleep_range(1000, 2000);
	}

	writel(0, reg + DMA_VP_ENABLE);
	readl(reg + DMA_VP_ENABLE);
	val = readl(base + DMA_AXI_USER_SELECT);
	val = (val & ~DMA_AXI_USER_SEL_MASK(vp)) | DMA_AXI_USER_SEL_PAT1(vp);
	writel(val, base + DMA_AXI_USER_SELECT);
}
