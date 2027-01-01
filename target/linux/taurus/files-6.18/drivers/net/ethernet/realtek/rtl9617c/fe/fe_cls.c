// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * RTL9617C L3FE 256-entry Classifier TCAM: generic hardware ACL, PBR,
 * stateless CIDR longest-prefix routing, per-rule QoS/Policer & Mirroring.
 *
 * RTL9617C Rev B silicon omits the legacy LPM (T3) and HashLite (T4) tables
 * (aal_lpm_* are no-op stubs with access_reg=0), so hardware prefix routing
 * and stateless ACL/PBR are implemented natively on the 256-row L3 CLS TCAM
 * (IPV4_SHORT /0..32, IPV6_SHORT /0..128, and 2-row FULL 5-tuple+L2 keys).
 *
 * Coexistence invariants (verified against OEM ca-ne.ko + fc_8277c.ko):
 *   - Rows 0..15   (prof 0 WAN) and 128..143 (prof 1 LAN): reserved for tunnel decap
 *   - Rows 16..127 (prof 0 WAN) and 144..255 (prof 1 LAN): managed here (224 rows)
 *   - Default FIBs 1024..1039 are NEVER touched.
 *   - Default rslt_type=1 merges cleanly with default FIB (rslt_type=0) and
 *     tunnel decap (rslt_type=3, pri=14); rules with override=1 use rslt_type=3,
 *     pri=15 to preempt tunnel decap.
 */

#include <linux/debugfs.h>
#include <linux/errno.h>
#include <linux/in.h>
#include <linux/in6.h>
#include <linux/inet.h>
#include <linux/kernel.h>
#include <linux/kstrtox.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include "../ni/ni_te_flow.h"
#include "fe_priv.h"
#include "fe_cls.h"

/* CLS Key header bits [351:337] */
#define CLS_HDR_MODE_BIT		337
#define CLS_HDR_PRI_BIT			338
#define CLS_HDR_RSLT_BIT		342
#define CLS_HDR_TYPE_BIT		344
#define CLS_HDR_VALID_BIT		347

#define CLS_KEY_TYPE_IPV4_SHORT		2U
#define CLS_KEY_TYPE_IPV6_SHORT		3U
#define CLS_KEY_TYPE_FULL		6U

/* FIB2 (fib_mode=2, 2 rows = 448 bits): Action Tail starts at T=267 */
#define CLS_FIB2_TAIL			267U
#define CLS_FIB2_MAC_SA_VLD_BIT		83U
#define CLS_FIB2_MAC_SA_BIT		84U
#define CLS_FIB2_MAC_DA_VLD_BIT		132U
#define CLS_FIB2_MAC_DA_BIT		133U
#define CLS_FIB2_POL23_VLD_BIT		390U
#define CLS_FIB2_POL3_EN_BIT		391U
#define CLS_FIB2_POL3_ID_BIT		392U
#define CLS_FIB2_POL2_MSB_EN_BIT	398U
#define CLS_FIB2_POL2_MSB_BIT		399U
#define CLS_FIB2_LSPID_VLD_BIT		402U
#define CLS_FIB2_LSPID_BIT		403U
#define CLS_FIB2_MODE_BIT		439U
#define CLS_FIB2_MODE_VAL		2U

/* Action Tail offsets (+k from CLS_FIB2_TAIL) */
#define CLS_T_POL_VLD			0U
#define CLS_T_POL_EN			3U
#define CLS_T_POL_BASE			5U
#define CLS_T_POL_GRP_VLD		18U
#define CLS_T_POL_GRP_ID		19U
#define CLS_T_IP_DSCP_UPD_EN		34U
#define CLS_T_IP_DSCP_SEL		36U
#define CLS_T_IP_DSCP			39U
#define CLS_T_COS_SEL			60U
#define CLS_T_COS			62U
#define CLS_T_MRR_VLD			65U
#define CLS_T_MRR_EN			66U
#define CLS_T_NO_DROP_VLD		67U
#define CLS_T_NO_DROP			68U
#define CLS_T_DPID_VLD			69U
#define CLS_T_DPID_PRI			70U
#define CLS_T_PERMIT			71U
#define CLS_T_DEEPQ			72U
#define CLS_T_MCGID			73U
#define CLS_T_MC			83U
#define CLS_T_STAGE2_VLD		101U
#define CLS_T_STAGE2_CTRL		102U
#define CLS_T_T2_CTRL_VLD		118U
#define CLS_T_T2_CTRL			119U

enum rtl_fe_cls_act_kind {
	CLS_ACT_DROP = 0,
	CLS_ACT_REDIRECT,
	CLS_ACT_TRAP,
	CLS_ACT_QOS,
};

struct rtl_fe_cls_rule {
	bool active;
	bool is_tail;		/* true for odd row belonging to a 2-row FULL rule */
	u8 profile;		/* 0=WAN/PON, 1=LAN */
	u8 key_type;		/* 2=IPV4_SHORT, 3=IPV6_SHORT, 6=FULL */
	u8 pri;			/* 0..15 (higher wins within same rslt_type) */
	u8 rslt_type;		/* 0..3 (default 1; 3 for override) */

	/* Match criteria */
	bool has_src;
	bool has_dst;
	bool is_ipv6;
	u8 src_plen;		/* 0..32 (v4) or 0..128 (v6) */
	u8 dst_plen;
	u32 src_ip[4];		/* [0]=MSB .. [3]=LSB for v6; [3]=v4 */
	u32 dst_ip[4];

	bool has_proto;
	u8 proto;

	u8 l4_port_mode;	/* 0=exact, 1=sport range, 2=dport range, 7=wildcard */
	u16 l4_sp;
	u16 l4_dp;

	bool has_dscp;
	u8 dscp;
	bool has_ecn;
	u8 ecn;
	bool has_vid;
	u16 vid;
	bool has_lspid;
	u8 lspid;
	bool has_frag;
	bool frag;
	bool has_ttl1;
	bool ttl1;
	bool has_mc;
	bool mc;
	bool has_mac_sa;
	u8 mac_sa[ETH_ALEN];
	bool has_tcp_flags;
	u16 tcp_flags;		/* 9-bit value */

	/* Action */
	enum rtl_fe_cls_act_kind action;
	u8 ldpid;		/* 0..63 for redirect (0x14=PE0, 0x15=PE1, 0x10=CPU0) */
	bool deepq;
	bool continue_hash;	/* 0=skip Hash (stateless PBR/drop), 1=merge Hash */
	bool set_cos;
	u8 cos;
	bool set_dscp;
	u8 new_dscp;
	bool set_pol1;
	u8 pol1_id;
	bool set_pol2;
	u8 pol2_id;
	bool set_pol3;
	u8 pol3_id;
	bool set_mirror;
	bool set_dmac;
	u8 dmac[ETH_ALEN];
	bool set_smac;
	u8 smac[ETH_ALEN];
};

struct rtl_fe_cls_state {
	struct rtl_fe_cls_rule rules[RTL_FE_CLS_PROFILES][RTL_FE_CLS_USER_ROWS];
	u8 port_pol3_slot[RTL_FE_CLS_PORT_POL3_SLOTS];
};

static inline unsigned int cls_profile_user_rows(u8 profile)
{
	return profile ? RTL_FE_CLS_LAN_USER_ROWS : RTL_FE_CLS_USER_ROWS;
}

static inline unsigned int cls_port_pol3_hw_row(unsigned int port_id)
{
	return RTL_FE_CLS_KEY_PROFILE_ENTRIES + RTL_FE_CLS_USER_BASE +
	       RTL_FE_CLS_LAN_USER_ROWS + 2U * port_id;
}

static inline void cls_bits_set(u32 *words, unsigned int bit,
				unsigned int width, u32 val)
{
	rtl_fe_bits_set(words, bit, width, val);
}

static void cls_pack_header(u32 row[RTL_FE_CLS_KEY_WORDS], u8 pri,
			    u8 rslt_type, u8 key_type, u8 valid_mask)
{
	cls_bits_set(row, CLS_HDR_MODE_BIT, 1, 0);
	cls_bits_set(row, CLS_HDR_PRI_BIT, 4, pri & 0xf);
	cls_bits_set(row, CLS_HDR_RSLT_BIT, 2, rslt_type & 0x3);
	cls_bits_set(row, CLS_HDR_TYPE_BIT, 3, key_type & 0x7);
	cls_bits_set(row, CLS_HDR_VALID_BIT, 4, valid_mask & 0xf);
}

static void cls_pack_ipv4_short(u32 row[RTL_FE_CLS_KEY_WORDS],
				const struct rtl_fe_cls_rule *r)
{
	memset(row, 0, RTL_FE_CLS_KEY_WORDS * sizeof(*row));

	/* Initialize all single-bit masks in sub0 [148:0] to 1 (wildcard) */
	cls_bits_set(row, 0, 3, r->l4_port_mode);
	cls_bits_set(row, 3, 16, r->l4_dp);
	cls_bits_set(row, 19, 16, r->l4_sp);
	if (r->l4_port_mode != 7) {
		cls_bits_set(row, 35, 1, 0);	/* msk_l4_vld = match */
		cls_bits_set(row, 36, 1, 1);	/* l4_vld = 1 */
	} else {
		cls_bits_set(row, 35, 1, 1);
	}
	cls_bits_set(row, 37, 1, 1);		/* msk_l3_chksum_err = wildcard */
	cls_bits_set(row, 39, 1, r->has_ttl1 ? r->ttl1 : 0);
	cls_bits_set(row, 40, 1, r->has_ttl1 ? 0 : 1);
	cls_bits_set(row, 41, 1, 1);		/* msk_spi = wildcard */
	cls_bits_set(row, 42, 1, r->has_frag ? 0 : 1);
	cls_bits_set(row, 43, 1, r->has_frag ? r->frag : 0);

	if (r->has_src) {
		cls_bits_set(row, 44, 1, 1);	/* ip_addr_type = SA */
		cls_bits_set(row, 45, 7, r->src_plen);
		cls_bits_set(row, 52, 32, r->src_ip[3]);
	} else if (r->has_dst) {
		cls_bits_set(row, 44, 1, 0);	/* ip_addr_type = DA */
		cls_bits_set(row, 45, 7, r->dst_plen);
		cls_bits_set(row, 52, 32, r->dst_ip[3]);
	} else {
		cls_bits_set(row, 44, 1, 0);
		cls_bits_set(row, 45, 7, 0);	/* /0 wildcard */
	}

	cls_bits_set(row, 84, 1, 1);		/* msk_ip_da_sa_equal */
	cls_bits_set(row, 86, 1, r->has_mc ? 0 : 1);
	cls_bits_set(row, 87, 1, r->has_mc ? r->mc : 0);
	cls_bits_set(row, 88, 1, r->has_proto ? 0 : 1);
	cls_bits_set(row, 89, 8, r->has_proto ? r->proto : 0);
	cls_bits_set(row, 97, 1, r->has_ecn ? 0 : 1);
	cls_bits_set(row, 98, 2, r->has_ecn ? r->ecn : 0);
	cls_bits_set(row, 100, 1, r->has_dscp ? 0 : 1);
	cls_bits_set(row, 101, 6, r->has_dscp ? r->dscp : 0);

	cls_bits_set(row, 107, 1, 1);		/* msk_top_dei */
	cls_bits_set(row, 109, 1, 1);		/* msk_top_802_1p */
	cls_bits_set(row, 113, 1, 1);		/* msk_top_vid_ptag */
	cls_bits_set(row, 115, 1, r->has_vid ? 0 : 1);
	cls_bits_set(row, 116, 12, r->has_vid ? r->vid : 0);
	cls_bits_set(row, 128, 1, 1);		/* msk_top_tpid_enc */
	cls_bits_set(row, 132, 1, r->has_vid ? 0 : 1);
	cls_bits_set(row, 133, 2, r->has_vid ? 1 : 0);

	cls_bits_set(row, 135, 1, 1);		/* msk_o_lspid */
	cls_bits_set(row, 142, 1, r->has_lspid ? 0 : 1);
	cls_bits_set(row, 143, 6, r->has_lspid ? r->lspid : 0);

	cls_pack_header(row, r->pri, r->rslt_type, CLS_KEY_TYPE_IPV4_SHORT,
			BIT(0));
}

static void cls_pack_ipv6_short(u32 row[RTL_FE_CLS_KEY_WORDS],
				const struct rtl_fe_cls_rule *r)
{
	const u32 *ip = NULL;
	u8 plen = 0;

	memset(row, 0, RTL_FE_CLS_KEY_WORDS * sizeof(*row));

	cls_bits_set(row, 0, 3, r->l4_port_mode);
	cls_bits_set(row, 3, 16, r->l4_dp);
	cls_bits_set(row, 19, 16, r->l4_sp);
	if (r->l4_port_mode != 7) {
		cls_bits_set(row, 35, 1, 0);
		cls_bits_set(row, 36, 1, 1);
	} else {
		cls_bits_set(row, 35, 1, 1);
	}
	cls_bits_set(row, 37, 1, r->has_ttl1 ? r->ttl1 : 0);
	cls_bits_set(row, 38, 1, r->has_ttl1 ? 0 : 1);
	cls_bits_set(row, 39, 1, 1);		/* msk_spi */
	cls_bits_set(row, 40, 1, r->has_frag ? 0 : 1);
	cls_bits_set(row, 41, 1, r->has_frag ? r->frag : 0);
	cls_bits_set(row, 42, 1, 1);		/* msk_ipv6_flow_lbl */

	if (r->has_src) {
		cls_bits_set(row, 63, 1, 1);	/* SA */
		plen = r->src_plen;
		ip = r->src_ip;
	} else if (r->has_dst) {
		cls_bits_set(row, 63, 1, 0);	/* DA */
		plen = r->dst_plen;
		ip = r->dst_ip;
	}
	cls_bits_set(row, 64, 9, plen);		/* {msk_h[1:0], msk_l[6:0]} */
	if (ip) {
		/* IPv6 word order: ip_0=LSBs (src_ip[3]), ip_3=MSBs (src_ip[0]) */
		cls_bits_set(row, 73, 32, ip[3]);
		cls_bits_set(row, 105, 32, ip[2]);
		cls_bits_set(row, 137, 32, ip[1]);
		cls_bits_set(row, 169, 32, ip[0]);
	}

	cls_bits_set(row, 201, 1, 1);		/* msk_ip_da_sa_equal */
	cls_bits_set(row, 203, 1, r->has_mc ? 0 : 1);
	cls_bits_set(row, 204, 1, r->has_mc ? r->mc : 0);
	cls_bits_set(row, 205, 1, r->has_proto ? 0 : 1);
	cls_bits_set(row, 206, 8, r->has_proto ? r->proto : 0);
	cls_bits_set(row, 214, 1, r->has_ecn ? 0 : 1);
	cls_bits_set(row, 215, 2, r->has_ecn ? r->ecn : 0);
	cls_bits_set(row, 217, 1, r->has_dscp ? 0 : 1);
	cls_bits_set(row, 218, 6, r->has_dscp ? r->dscp : 0);

	cls_bits_set(row, 224, 1, 1);		/* msk_top_dei */
	cls_bits_set(row, 226, 1, 1);		/* msk_top_802_1p */
	cls_bits_set(row, 230, 1, 1);		/* msk_top_vid_ptag */
	cls_bits_set(row, 232, 1, r->has_vid ? 0 : 1);
	cls_bits_set(row, 233, 12, r->has_vid ? r->vid : 0);
	cls_bits_set(row, 245, 1, 1);		/* msk_top_tpid_enc */
	cls_bits_set(row, 249, 1, r->has_vid ? 0 : 1);
	cls_bits_set(row, 250, 2, r->has_vid ? 1 : 0);

	cls_bits_set(row, 252, 1, 1);		/* msk_o_lspid */
	cls_bits_set(row, 259, 1, r->has_lspid ? 0 : 1);
	cls_bits_set(row, 260, 6, r->has_lspid ? r->lspid : 0);

	cls_pack_header(row, r->pri, r->rslt_type, CLS_KEY_TYPE_IPV6_SHORT,
			BIT(0));
}

static void cls_pack_full(u32 even[RTL_FE_CLS_KEY_WORDS],
			  u32 odd[RTL_FE_CLS_KEY_WORDS],
			  const struct rtl_fe_cls_rule *r)
{
	unsigned int i;

	memset(even, 0, RTL_FE_CLS_KEY_WORDS * sizeof(*even));
	memset(odd, 0, RTL_FE_CLS_KEY_WORDS * sizeof(*odd));

	/* Initialize KEY6 wildcard masks ("don't-care" = 1) per ca-ne.ko. */
	even[0] = ~0U;
	even[1] = GENMASK(19, 0) | (0xfU << 25);
	for (i = 0; i < 8; i++)
		odd[i] = ~0U;
	odd[8] = GENMASK(26, 0);

	/* EVEN [351:0] */
	if (r->has_tcp_flags) {
		cls_bits_set(even, 0, 2, 1);	/* exact/masked TCP flags */
		cls_bits_set(even, 2, 9, r->tcp_flags);
	} else {
		cls_bits_set(even, 0, 2, 0);	/* wildcard */
	}

	cls_bits_set(even, 11, 3, r->l4_port_mode);
	cls_bits_set(even, 14, 16, r->l4_dp);
	cls_bits_set(even, 30, 16, r->l4_sp);
	if (r->l4_port_mode != 7) {
		cls_bits_set(even, 46, 1, 0);
		cls_bits_set(even, 47, 1, 1);
	}
	if (r->has_ttl1) {
		cls_bits_set(even, 50, 1, r->ttl1);
		cls_bits_set(even, 51, 1, 0);
	}
	if (r->has_frag) {
		cls_bits_set(even, 53, 1, 0);
		cls_bits_set(even, 54, 1, r->frag);
	}
	if (r->has_mc) {
		cls_bits_set(even, 59, 1, 0);
		cls_bits_set(even, 60, 1, r->mc);
	}

	/* IP DA [69:61] prefix len, [197:70] addr */
	cls_bits_set(even, 61, 9, r->has_dst ? r->dst_plen : 0);
	if (r->has_dst) {
		if (r->is_ipv6) {
			cls_bits_set(even, 70, 32, r->dst_ip[3]);
			cls_bits_set(even, 102, 32, r->dst_ip[2]);
			cls_bits_set(even, 134, 32, r->dst_ip[1]);
			cls_bits_set(even, 166, 32, r->dst_ip[0]);
		} else {
			cls_bits_set(even, 70, 32, r->dst_ip[3]);
		}
	}

	/* IP SA [206:198] prefix len, [334:207] addr */
	cls_bits_set(even, 198, 9, r->has_src ? r->src_plen : 0);
	if (r->has_src) {
		if (r->is_ipv6) {
			cls_bits_set(even, 207, 32, r->src_ip[3]);
			cls_bits_set(even, 239, 32, r->src_ip[2]);
			cls_bits_set(even, 271, 32, r->src_ip[1]);
			cls_bits_set(even, 303, 32, r->src_ip[0]);
		} else {
			cls_bits_set(even, 207, 32, r->src_ip[3]);
		}
	}
	cls_bits_set(even, 335, 2, 0);		/* independent DA/SA prefixes */
	cls_pack_header(even, r->pri, r->rslt_type, CLS_KEY_TYPE_FULL, BIT(0));

	/* ODD [703:352] (offsets below are bit - 352) */
	if (r->has_proto) {
		cls_bits_set(odd, 0, 1, 0);
		cls_bits_set(odd, 1, 8, r->proto);
	}
	if (r->has_ecn) {
		cls_bits_set(odd, 9, 1, 0);
		cls_bits_set(odd, 10, 2, r->ecn);
	}
	if (r->has_dscp) {
		cls_bits_set(odd, 12, 1, 0);
		cls_bits_set(odd, 13, 6, r->dscp);
	}
	if (r->has_src || r->has_dst || r->has_proto || r->has_dscp ||
	    r->has_ecn || r->l4_port_mode != 7) {
		cls_bits_set(odd, 19, 1, 0);	/* msk_ip_ver */
		cls_bits_set(odd, 20, 1, r->is_ipv6 ? 1 : 0);
		cls_bits_set(odd, 21, 1, 0);	/* msk_ip_vld */
		cls_bits_set(odd, 22, 1, 1);
	}
	if (r->has_vid) {
		cls_bits_set(odd, 76, 2, 0);	/* vid_ctl = exact top_vid */
		cls_bits_set(odd, 78, 12, r->vid);
		cls_bits_set(odd, 94, 1, 0);	/* msk_vlan_cnt */
		cls_bits_set(odd, 95, 2, 1);
	}
	if (r->has_mac_sa) {
		cls_bits_set(odd, 114, 1, 0);	/* msk_mac_sa */
		for (i = 0; i < ETH_ALEN; i++)
			cls_bits_set(odd, 115 + (ETH_ALEN - 1 - i) * 8, 8,
				     r->mac_sa[i]);
	}
	if (r->has_lspid) {
		cls_bits_set(odd, 276, 1, 0);	/* msk_lspid */
		cls_bits_set(odd, 277, 6, r->lspid);
	}
}

static void cls_pack_fib2(u32 fib0[RTL_FE_CLASSIFIER_WORDS],
			  u32 fib1[RTL_FE_CLASSIFIER_WORDS],
			  const struct rtl_fe_cls_rule *r)
{
	u32 fib[RTL_FE_CLASSIFIER_WORDS * 2] = { 0 };
	const unsigned int t = CLS_FIB2_TAIL;
	unsigned int i;

	/* Optional L2 MAC rewrite (FIB2 prefix [180:83]) */
	if (r->set_smac) {
		cls_bits_set(fib, CLS_FIB2_MAC_SA_VLD_BIT, 1, 1);
		for (i = 0; i < ETH_ALEN; i++)
			cls_bits_set(fib, CLS_FIB2_MAC_SA_BIT +
				     (ETH_ALEN - 1 - i) * 8, 8, r->smac[i]);
	}
	if (r->set_dmac) {
		cls_bits_set(fib, CLS_FIB2_MAC_DA_VLD_BIT, 1, 1);
		for (i = 0; i < ETH_ALEN; i++)
			cls_bits_set(fib, CLS_FIB2_MAC_DA_BIT +
				     (ETH_ALEN - 1 - i) * 8, 8, r->dmac[i]);
	}

	/* Policing: POL1 (8b), POL2 (6b split LSB+MSB), POL3 (6b) */
	if (r->set_pol1) {
		cls_bits_set(fib, t + CLS_T_POL_VLD, 1, 1);
		cls_bits_set(fib, t + CLS_T_POL_EN, 2, 2);	/* L3 policer */
		cls_bits_set(fib, t + CLS_T_POL_BASE, 8, r->pol1_id);
	}
	if (r->set_pol2) {
		cls_bits_set(fib, t + CLS_T_POL_VLD, 1, 1);
		cls_bits_set(fib, t + CLS_T_POL_GRP_VLD, 1, 1);
		cls_bits_set(fib, t + CLS_T_POL_GRP_ID, 3, r->pol2_id & 0x7);
		cls_bits_set(fib, CLS_FIB2_POL23_VLD_BIT, 1, 1);
		cls_bits_set(fib, CLS_FIB2_POL2_MSB_EN_BIT, 1, 1);
		cls_bits_set(fib, CLS_FIB2_POL2_MSB_BIT, 3,
			     (r->pol2_id >> 3) & 0x7);
	}
	if (r->set_pol3) {
		cls_bits_set(fib, CLS_FIB2_POL23_VLD_BIT, 1, 1);
		cls_bits_set(fib, CLS_FIB2_POL3_EN_BIT, 1, 1);
		cls_bits_set(fib, CLS_FIB2_POL3_ID_BIT, 6, r->pol3_id & 0x3f);
	}

	/* DSCP / CoS / Per-rule Mirror */
	if (r->set_dscp) {
		cls_bits_set(fib, t + CLS_T_IP_DSCP_UPD_EN, 2, 3);
		cls_bits_set(fib, t + CLS_T_IP_DSCP_SEL, 3, 1);
		cls_bits_set(fib, t + CLS_T_IP_DSCP, 6, r->new_dscp & 0x3f);
	}
	if (r->set_cos) {
		cls_bits_set(fib, t + CLS_T_COS_SEL, 2, 1);	/* OEM verified: 1=FIB */
		cls_bits_set(fib, t + CLS_T_COS, 3, r->cos & 0x7);
		if (r->cos >= 6) {
			cls_bits_set(fib, t + CLS_T_NO_DROP_VLD, 1, 1);
			cls_bits_set(fib, t + CLS_T_NO_DROP, 1, 1);
		}
	}
	if (r->set_mirror) {
		cls_bits_set(fib, t + CLS_T_MRR_VLD, 1, 1);
		cls_bits_set(fib, t + CLS_T_MRR_EN, 1, 1);
	}

	/* Forwarding / Drop / Hash stage control */
	switch (r->action) {
	case CLS_ACT_DROP:
		cls_bits_set(fib, t + CLS_T_DPID_VLD, 1, 1);
		cls_bits_set(fib, t + CLS_T_DPID_PRI, 1, 1);
		cls_bits_set(fib, t + CLS_T_PERMIT, 1, 0);
		cls_bits_set(fib, t + CLS_T_STAGE2_VLD, 1, 1);
		cls_bits_set(fib, t + CLS_T_STAGE2_CTRL, 1, 1);
		cls_bits_set(fib, t + CLS_T_T2_CTRL_VLD, 1, 1);
		cls_bits_set(fib, t + CLS_T_T2_CTRL, 4, 0xf);
		break;
	case CLS_ACT_TRAP:
	case CLS_ACT_REDIRECT:
		cls_bits_set(fib, t + CLS_T_DPID_VLD, 1, 1);
		cls_bits_set(fib, t + CLS_T_DPID_PRI, 1, 1);
		cls_bits_set(fib, t + CLS_T_PERMIT, 1, 1);
		cls_bits_set(fib, t + CLS_T_DEEPQ, 1, r->deepq ? 1 : 0);
		cls_bits_set(fib, t + CLS_T_MCGID, 10,
			     r->action == CLS_ACT_TRAP ? 0x10U : r->ldpid);
		cls_bits_set(fib, t + CLS_T_MC, 1, 0);
		cls_bits_set(fib, t + CLS_T_STAGE2_VLD, 1, 1);
		cls_bits_set(fib, t + CLS_T_STAGE2_CTRL, 1,
			     r->continue_hash ? 0 : 1);
		cls_bits_set(fib, t + CLS_T_T2_CTRL_VLD, 1, 1);
		cls_bits_set(fib, t + CLS_T_T2_CTRL, 4,
			     r->continue_hash ? 0U : 0xfU);
		break;
	case CLS_ACT_QOS:
		cls_bits_set(fib, t + CLS_T_STAGE2_VLD, 1, 1);
		cls_bits_set(fib, t + CLS_T_STAGE2_CTRL, 1, 0);
		cls_bits_set(fib, t + CLS_T_T2_CTRL_VLD, 1, 1);
		cls_bits_set(fib, t + CLS_T_T2_CTRL, 4, 0);
		break;
	}

	cls_bits_set(fib, CLS_FIB2_MODE_BIT, 3, CLS_FIB2_MODE_VAL);
	memcpy(fib0, fib, RTL_FE_CLASSIFIER_WORDS * sizeof(u32));
	memcpy(fib1, fib + RTL_FE_CLASSIFIER_WORDS,
	       RTL_FE_CLASSIFIER_WORDS * sizeof(u32));
}

static unsigned int cls_hw_row(u8 profile, unsigned int slot)
{
	return profile * RTL_FE_CLS_KEY_PROFILE_ENTRIES +
	       RTL_FE_CLS_USER_BASE + slot;
}

static int cls_hw_install_locked(struct rtl_fe *fe, u8 profile,
				 unsigned int slot,
				 const struct rtl_fe_cls_rule *r)
{
	u32 even[RTL_FE_CLS_KEY_WORDS], odd[RTL_FE_CLS_KEY_WORDS];
	u32 fib0[RTL_FE_CLASSIFIER_WORDS], fib1[RTL_FE_CLASSIFIER_WORDS];
	u32 zero[RTL_FE_CLS_KEY_WORDS] = { 0 };
	unsigned int row = cls_hw_row(profile, slot);
	unsigned int fib_idx;
	int ret;

	cls_pack_fib2(fib0, fib1, r);

	if (r->key_type == CLS_KEY_TYPE_FULL) {
		if ((row & 1U) || slot + 1 >= cls_profile_user_rows(profile))
			return -EINVAL;
		cls_pack_full(even, odd, r);
		fib_idx = rtl_fe_cls_dual_fib_index(row);
		/* Write FIB before arming valid CAM key */
		ret = rtl_fe_classifier_write(fe, fib_idx, fib0);
		if (ret)
			return ret;
		ret = rtl_fe_classifier_write(fe, fib_idx + 1, fib1);
		if (ret)
			return ret;
		ret = rtl_fe_cls_key_write(fe, row + 1, odd);
		if (ret)
			return ret;
		ret = rtl_fe_cls_key_write(fe, row, even);
		if (ret) {
			rtl_fe_cls_key_write(fe, row + 1, zero);
			return ret;
		}
		return 0;
	}

	if (r->key_type == CLS_KEY_TYPE_IPV6_SHORT)
		cls_pack_ipv6_short(even, r);
	else
		cls_pack_ipv4_short(even, r);

	fib_idx = row << 2;
	ret = rtl_fe_classifier_write(fe, fib_idx, fib0);
	if (ret)
		return ret;
	ret = rtl_fe_classifier_write(fe, fib_idx + 1, fib1);
	if (ret)
		return ret;
	return rtl_fe_cls_key_write(fe, row, even);
}

static int cls_hw_remove_locked(struct rtl_fe *fe, u8 profile,
				unsigned int slot)
{
	struct rtl_fe_cls_state *st = fe->cls;
	struct rtl_fe_cls_rule *r;
	u32 zero_key[RTL_FE_CLS_KEY_WORDS] = { 0 };
	u32 zero_fib[RTL_FE_CLASSIFIER_WORDS] = { 0 };
	unsigned int row, fib_idx;
	int ret;

	if (!st || profile >= RTL_FE_CLS_PROFILES ||
	    slot >= cls_profile_user_rows(profile))
		return -EINVAL;

	r = &st->rules[profile][slot];
	if (!r->active || r->is_tail)
		return -ENOENT;

	row = cls_hw_row(profile, slot);
	if (r->key_type == CLS_KEY_TYPE_FULL) {
		ret = rtl_fe_cls_clear_pair(fe, row);
		if (ret)
			return ret;
		memset(&st->rules[profile][slot + 1], 0, sizeof(*r));
	} else {
		ret = rtl_fe_cls_key_write(fe, row, zero_key);
		if (ret)
			return ret;
		fib_idx = row << 2;
		rtl_fe_classifier_write(fe, fib_idx, zero_fib);
		rtl_fe_classifier_write(fe, fib_idx + 1, zero_fib);
	}
	memset(r, 0, sizeof(*r));
	return 0;
}

static int cls_parse_cidr(const char *s, bool *is_ipv6, u32 ip[4], u8 *plen)
{
	char copy[64], *slash;
	u8 raw[16] = { 0 };
	unsigned int p;
	int ret;

	if (strscpy(copy, s, sizeof(copy)) < 0)
		return -EINVAL;
	slash = strchr(copy, '/');
	if (slash)
		*slash++ = '\0';

	if (strchr(copy, ':')) {
		if (!in6_pton(copy, -1, raw, -1, NULL))
			return -EINVAL;
		*is_ipv6 = true;
		p = 128;
		if (slash) {
			ret = kstrtouint(slash, 10, &p);
			if (ret || p > 128)
				return -EINVAL;
		}
		ip[0] = ((u32)raw[0] << 24) | ((u32)raw[1] << 16) |
			((u32)raw[2] << 8) | raw[3];
		ip[1] = ((u32)raw[4] << 24) | ((u32)raw[5] << 16) |
			((u32)raw[6] << 8) | raw[7];
		ip[2] = ((u32)raw[8] << 24) | ((u32)raw[9] << 16) |
			((u32)raw[10] << 8) | raw[11];
		ip[3] = ((u32)raw[12] << 24) | ((u32)raw[13] << 16) |
			((u32)raw[14] << 8) | raw[15];
		*plen = p;
		return 0;
	}

	if (!in4_pton(copy, -1, raw, -1, NULL))
		return -EINVAL;
	*is_ipv6 = false;
	p = 32;
	if (slash) {
		ret = kstrtouint(slash, 10, &p);
		if (ret || p > 32)
			return -EINVAL;
	}
	ip[0] = ip[1] = ip[2] = 0;
	ip[3] = ((u32)raw[0] << 24) | ((u32)raw[1] << 16) |
		((u32)raw[2] << 8) | raw[3];
	*plen = p;
	return 0;
}

static int cls_parse_mac(const char *s, u8 mac[ETH_ALEN])
{
	unsigned int m[ETH_ALEN], i;

	if (sscanf(s, "%2x:%2x:%2x:%2x:%2x:%2x",
		   &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != ETH_ALEN)
		return -EINVAL;
	for (i = 0; i < ETH_ALEN; i++) {
		if (m[i] > 0xff)
			return -EINVAL;
		mac[i] = m[i];
	}
	return 0;
}

static int cls_parse_proto(const char *s, u8 *proto)
{
	unsigned int v;

	if (!strcmp(s, "tcp"))
		*proto = IPPROTO_TCP;
	else if (!strcmp(s, "udp"))
		*proto = IPPROTO_UDP;
	else if (!strcmp(s, "icmp"))
		*proto = IPPROTO_ICMP;
	else if (!strcmp(s, "icmpv6"))
		*proto = IPPROTO_ICMPV6;
	else if (!strcmp(s, "gre"))
		*proto = IPPROTO_GRE;
	else if (!strcmp(s, "esp"))
		*proto = IPPROTO_ESP;
	else {
		if (kstrtouint(s, 0, &v) || v > 255)
			return -EINVAL;
		*proto = v;
	}
	return 0;
}

static int cls_parse_port_spec(const char *s, u16 *lo, u16 *hi, bool *is_range)
{
	char copy[32], *dash;
	unsigned int a, b;

	if (strscpy(copy, s, sizeof(copy)) < 0)
		return -EINVAL;
	dash = strchr(copy, '-');
	if (!dash) {
		if (kstrtouint(copy, 0, &a) || a > 65535)
			return -EINVAL;
		*lo = a;
		*hi = a;
		*is_range = false;
		return 0;
	}
	*dash++ = '\0';
	if (kstrtouint(copy, 0, &a) || kstrtouint(dash, 0, &b) ||
	    a > 65535 || b > 65535 || a > b)
		return -EINVAL;
	*lo = a;
	*hi = b;
	*is_range = true;
	return 0;
}

static int cls_cmd_add(struct rtl_fe *fe, char *cursor)
{
	struct rtl_fe_cls_state *st = fe->cls;
	struct rtl_fe_cls_rule r = { };
	int req_slot = -1;
	bool pri_set = false, rslt_set = false, force_full = false;
	bool has_sport = false, has_dport = false;
	bool sp_range = false, dp_range = false;
	u16 sp_lo = 0, sp_hi = 0, dp_lo = 0, dp_hi = 0;
	char *tok;
	unsigned int slot, val;
	int ret;

	r.profile = 1;			/* default LAN profile */
	r.rslt_type = 1;		/* safe coexistence with default FIB(0) & tunnels(3) */
	r.l4_port_mode = 7;		/* wildcard */
	r.action = CLS_ACT_DROP;

	while ((tok = strsep(&cursor, " \t\r\n")) != NULL) {
		char *eq, *k, *v;

		if (!*tok)
			continue;
		eq = strchr(tok, '=');
		if (!eq)
			return -EINVAL;
		*eq++ = '\0';
		k = tok;
		v = eq;

		if (!strcmp(k, "profile")) {
			if (!strcmp(v, "wan") || !strcmp(v, "0"))
				r.profile = 0;
			else if (!strcmp(v, "lan") || !strcmp(v, "1"))
				r.profile = 1;
			else
				return -EINVAL;
		} else if (!strcmp(k, "slot") || !strcmp(k, "id")) {
			if (kstrtouint(v, 0, &val) || val >= RTL_FE_CLS_USER_ROWS)
				return -EINVAL;
			req_slot = val;
		} else if (!strcmp(k, "type")) {
			if (!strcmp(v, "full"))
				force_full = true;
			else if (!strcmp(v, "v6"))
				r.is_ipv6 = true;
			else if (!strcmp(v, "v4") || !strcmp(v, "auto"))
				;
			else
				return -EINVAL;
		} else if (!strcmp(k, "pri")) {
			if (kstrtouint(v, 0, &val) || val > 15)
				return -EINVAL;
			r.pri = val;
			pri_set = true;
		} else if (!strcmp(k, "rslt")) {
			if (kstrtouint(v, 0, &val) || val > 3)
				return -EINVAL;
			r.rslt_type = val;
			rslt_set = true;
		} else if (!strcmp(k, "override")) {
			if (kstrtouint(v, 0, &val) || val > 1)
				return -EINVAL;
			if (val) {
				r.rslt_type = 3;
				if (!pri_set)
					r.pri = 15;
				rslt_set = true;
			}
		} else if (!strcmp(k, "src")) {
			bool v6;

			ret = cls_parse_cidr(v, &v6, r.src_ip, &r.src_plen);
			if (ret)
				return ret;
			if (r.has_dst && r.is_ipv6 != v6)
				return -EINVAL;
			r.is_ipv6 = v6;
			r.has_src = true;
		} else if (!strcmp(k, "dst")) {
			bool v6;

			ret = cls_parse_cidr(v, &v6, r.dst_ip, &r.dst_plen);
			if (ret)
				return ret;
			if (r.has_src && r.is_ipv6 != v6)
				return -EINVAL;
			r.is_ipv6 = v6;
			r.has_dst = true;
		} else if (!strcmp(k, "proto")) {
			ret = cls_parse_proto(v, &r.proto);
			if (ret)
				return ret;
			r.has_proto = true;
		} else if (!strcmp(k, "sport")) {
			ret = cls_parse_port_spec(v, &sp_lo, &sp_hi, &sp_range);
			if (ret)
				return ret;
			has_sport = true;
		} else if (!strcmp(k, "dport")) {
			ret = cls_parse_port_spec(v, &dp_lo, &dp_hi, &dp_range);
			if (ret)
				return ret;
			has_dport = true;
		} else if (!strcmp(k, "dscp")) {
			if (kstrtouint(v, 0, &val) || val > 63)
				return -EINVAL;
			r.has_dscp = true;
			r.dscp = val;
		} else if (!strcmp(k, "ecn")) {
			if (kstrtouint(v, 0, &val) || val > 3)
				return -EINVAL;
			r.has_ecn = true;
			r.ecn = val;
		} else if (!strcmp(k, "vid")) {
			if (kstrtouint(v, 0, &val) || val > 4095)
				return -EINVAL;
			r.has_vid = true;
			r.vid = val;
		} else if (!strcmp(k, "lspid")) {
			if (kstrtouint(v, 0, &val) || val > 63)
				return -EINVAL;
			r.has_lspid = true;
			r.lspid = val;
		} else if (!strcmp(k, "frag")) {
			if (kstrtouint(v, 0, &val) || val > 1)
				return -EINVAL;
			r.has_frag = true;
			r.frag = val;
		} else if (!strcmp(k, "ttl1")) {
			if (kstrtouint(v, 0, &val) || val > 1)
				return -EINVAL;
			r.has_ttl1 = true;
			r.ttl1 = val;
		} else if (!strcmp(k, "mc")) {
			if (kstrtouint(v, 0, &val) || val > 1)
				return -EINVAL;
			r.has_mc = true;
			r.mc = val;
		} else if (!strcmp(k, "mac_sa")) {
			ret = cls_parse_mac(v, r.mac_sa);
			if (ret)
				return ret;
			r.has_mac_sa = true;
		} else if (!strcmp(k, "tcp_flags")) {
			if (kstrtouint(v, 0, &val) || val > 0x1ff)
				return -EINVAL;
			r.has_tcp_flags = true;
			r.tcp_flags = val;
		} else if (!strcmp(k, "action")) {
			if (!strcmp(v, "drop"))
				r.action = CLS_ACT_DROP;
			else if (!strcmp(v, "redirect") || !strcmp(v, "pbr"))
				r.action = CLS_ACT_REDIRECT;
			else if (!strcmp(v, "trap"))
				r.action = CLS_ACT_TRAP;
			else if (!strcmp(v, "qos") || !strcmp(v, "permit") ||
				 !strcmp(v, "mirror"))
				r.action = CLS_ACT_QOS;
			else
				return -EINVAL;
		} else if (!strcmp(k, "ldpid")) {
			if (!strcmp(v, "pe0"))
				val = 0x14;
			else if (!strcmp(v, "pe1"))
				val = 0x15;
			else if (!strcmp(v, "cpu0"))
				val = 0x10;
			else if (kstrtouint(v, 0, &val) || val > 63)
				return -EINVAL;
			r.ldpid = val;
		} else if (!strcmp(k, "deepq")) {
			if (kstrtouint(v, 0, &val) || val > 1)
				return -EINVAL;
			r.deepq = val;
		} else if (!strcmp(k, "continue")) {
			if (kstrtouint(v, 0, &val) || val > 1)
				return -EINVAL;
			r.continue_hash = val;
		} else if (!strcmp(k, "set_cos")) {
			if (kstrtouint(v, 0, &val) || val > 7)
				return -EINVAL;
			r.set_cos = true;
			r.cos = val;
		} else if (!strcmp(k, "set_dscp")) {
			if (kstrtouint(v, 0, &val) || val > 63)
				return -EINVAL;
			r.set_dscp = true;
			r.new_dscp = val;
		} else if (!strcmp(k, "pol1")) {
			if (kstrtouint(v, 0, &val) || val > 255)
				return -EINVAL;
			r.set_pol1 = true;
			r.pol1_id = val;
		} else if (!strcmp(k, "pol2")) {
			if (kstrtouint(v, 0, &val) || val > 63)
				return -EINVAL;
			r.set_pol2 = true;
			r.pol2_id = val;
		} else if (!strcmp(k, "pol3")) {
			if (kstrtouint(v, 0, &val) || val > 63)
				return -EINVAL;
			r.set_pol3 = true;
			r.pol3_id = val;
		} else if (!strcmp(k, "mirror")) {
			if (kstrtouint(v, 0, &val) || val > 1)
				return -EINVAL;
			r.set_mirror = val;
		} else if (!strcmp(k, "dmac")) {
			ret = cls_parse_mac(v, r.dmac);
			if (ret)
				return ret;
			r.set_dmac = true;
		} else if (!strcmp(k, "smac")) {
			ret = cls_parse_mac(v, r.smac);
			if (ret)
				return ret;
			r.set_smac = true;
		} else {
			return -EINVAL;
		}
	}

	/* Encode L4 port mode */
	if (has_sport && has_dport) {
		if (sp_range || dp_range)
			return -EINVAL;
		r.l4_port_mode = 0;	/* exact (sport, dport) */
		r.l4_sp = sp_lo;
		r.l4_dp = dp_lo;
	} else if (has_sport) {
		r.l4_port_mode = 1;	/* sport range [l4_sp..l4_dp] */
		r.l4_sp = sp_lo;
		r.l4_dp = sp_hi;
	} else if (has_dport) {
		r.l4_port_mode = 2;	/* dport range [l4_sp..l4_dp] */
		r.l4_sp = dp_lo;
		r.l4_dp = dp_hi;
	} else {
		r.l4_port_mode = 7;	/* wildcard */
	}

	/* Choose key type automatically if not forced to FULL */
	if (force_full || (r.has_src && r.has_dst) || r.has_mac_sa ||
	    r.has_tcp_flags)
		r.key_type = CLS_KEY_TYPE_FULL;
	else if (r.is_ipv6)
		r.key_type = CLS_KEY_TYPE_IPV6_SHORT;
	else
		r.key_type = CLS_KEY_TYPE_IPV4_SHORT;

	/* Auto-derive priority from CIDR prefix length for LPM-style routing */
	if (!pri_set) {
		unsigned int plen = max(r.has_dst ? r.dst_plen : 0,
					r.has_src ? r.src_plen : 0);
		unsigned int max_p = r.is_ipv6 ? 128U : 32U;

		if (plen)
			r.pri = min(14U, (plen * 14U) / max_p);
		else
			r.pri = 7;
		if (rslt_set && r.rslt_type == 3)
			r.pri = 15;
	}

	mutex_lock(&fe->lock);
	{
		unsigned int max_rows = cls_profile_user_rows(r.profile);

		if (req_slot >= 0) {
			slot = req_slot;
			if (r.key_type == CLS_KEY_TYPE_FULL) {
				if ((cls_hw_row(r.profile, slot) & 1U) ||
				    slot + 1 >= max_rows ||
				    st->rules[r.profile][slot].active ||
				    st->rules[r.profile][slot + 1].active) {
					mutex_unlock(&fe->lock);
					return -EBUSY;
				}
			} else if (slot >= max_rows) {
				mutex_unlock(&fe->lock);
				return -EINVAL;
			} else if (st->rules[r.profile][slot].active) {
				mutex_unlock(&fe->lock);
				return -EBUSY;
			}
		} else if (r.key_type == CLS_KEY_TYPE_FULL) {
			for (slot = 0; slot + 1 < max_rows; slot += 2) {
				if (!st->rules[r.profile][slot].active &&
				    !st->rules[r.profile][slot + 1].active)
					break;
			}
			if (slot + 1 >= max_rows) {
				mutex_unlock(&fe->lock);
				return -ENOSPC;
			}
		} else {
			for (slot = 0; slot < max_rows; slot++) {
				if (!st->rules[r.profile][slot].active)
					break;
			}
			if (slot >= max_rows) {
				mutex_unlock(&fe->lock);
				return -ENOSPC;
			}
		}
	}

	r.active = true;
	ret = cls_hw_install_locked(fe, r.profile, slot, &r);
	if (!ret) {
		st->rules[r.profile][slot] = r;
		if (r.key_type == CLS_KEY_TYPE_FULL) {
			memset(&st->rules[r.profile][slot + 1], 0, sizeof(r));
			st->rules[r.profile][slot + 1].active = true;
			st->rules[r.profile][slot + 1].is_tail = true;
		}
	}
	mutex_unlock(&fe->lock);
	return ret;
}

static int cls_cmd_flush(struct rtl_fe *fe, const char *which)
{
	unsigned int p, p_start = 0, p_end = RTL_FE_CLS_PROFILES, slot;

	if (which && *which) {
		if (!strcmp(which, "wan") || !strcmp(which, "0")) {
			p_start = 0;
			p_end = 1;
		} else if (!strcmp(which, "lan") || !strcmp(which, "1")) {
			p_start = 1;
			p_end = 2;
		} else if (strcmp(which, "all")) {
			return -EINVAL;
		}
	}

	mutex_lock(&fe->lock);
	for (p = p_start; p < p_end; p++) {
		unsigned int max_rows = cls_profile_user_rows(p);

		for (slot = 0; slot < max_rows; slot++) {
			if (fe->cls->rules[p][slot].active &&
			    !fe->cls->rules[p][slot].is_tail)
				cls_hw_remove_locked(fe, p, slot);
		}
	}
	mutex_unlock(&fe->lock);
	return 0;
}

static const char *cls_act_name(enum rtl_fe_cls_act_kind a)
{
	switch (a) {
	case CLS_ACT_DROP:
		return "drop";
	case CLS_ACT_REDIRECT:
		return "redirect";
	case CLS_ACT_TRAP:
		return "trap";
	case CLS_ACT_QOS:
		return "qos";
	default:
		return "unknown";
	}
}

static const char *cls_type_name(u8 t)
{
	switch (t) {
	case CLS_KEY_TYPE_IPV4_SHORT:
		return "v4";
	case CLS_KEY_TYPE_IPV6_SHORT:
		return "v6";
	case CLS_KEY_TYPE_FULL:
		return "full";
	default:
		return "other";
	}
}

static void cls_seq_ip(struct seq_file *s, bool v6, const u32 ip[4], u8 plen)
{
	if (v6) {
		__be32 be[4] = {
			htonl(ip[0]), htonl(ip[1]), htonl(ip[2]), htonl(ip[3]),
		};
		seq_printf(s, "%pI6c/%u", be, plen);
	} else {
		__be32 be = htonl(ip[3]);

		seq_printf(s, "%pI4/%u", &be, plen);
	}
}

static int rtl_fe_cls_show(struct seq_file *s, void *unused)
{
	struct rtl_fe *fe = s->private;
	struct rtl_fe_cls_state *st = fe->cls;
	unsigned int p, slot, used[RTL_FE_CLS_PROFILES] = { 0 };
	unsigned int port_pol3_used = 0;

	if (!st)
		return -ENODEV;

	mutex_lock(&fe->lock);
	for (p = 0; p < RTL_FE_CLS_PROFILES; p++) {
		unsigned int max_rows = cls_profile_user_rows(p);

		for (slot = 0; slot < max_rows; slot++)
			if (st->rules[p][slot].active)
				used[p]++;
	}
	for (slot = 0; slot < RTL_FE_CLS_PORT_POL3_SLOTS; slot++)
		if (st->port_pol3_slot[slot])
			port_pol3_used++;

	seq_printf(s, "wan_rows=%u/%u lan_rows=%u/%u reserved_tunnel_rows=0..15,128..143 port_pol3_rows=242..255(%u)\n",
		   used[0], cls_profile_user_rows(0),
		   used[1], cls_profile_user_rows(1),
		   port_pol3_used);

	for (p = 0; p < RTL_FE_CLS_PROFILES; p++) {
		unsigned int max_rows = cls_profile_user_rows(p);

		for (slot = 0; slot < max_rows; slot++) {
			const struct rtl_fe_cls_rule *r = &st->rules[p][slot];

			if (!r->active || r->is_tail)
				continue;

			seq_printf(s, "rule profile=%s slot=%u hw_row=%u type=%s pri=%u rslt=%u",
				   p ? "lan" : "wan", slot, cls_hw_row(p, slot),
				   cls_type_name(r->key_type), r->pri,
				   r->rslt_type);

			if (r->has_src) {
				seq_puts(s, " src=");
				cls_seq_ip(s, r->is_ipv6, r->src_ip, r->src_plen);
			}
			if (r->has_dst) {
				seq_puts(s, " dst=");
				cls_seq_ip(s, r->is_ipv6, r->dst_ip, r->dst_plen);
			}
			if (r->has_proto)
				seq_printf(s, " proto=%u", r->proto);
			if (r->l4_port_mode == 0)
				seq_printf(s, " sport=%u dport=%u", r->l4_sp, r->l4_dp);
			else if (r->l4_port_mode == 1)
				seq_printf(s, " sport=%u-%u", r->l4_sp, r->l4_dp);
			else if (r->l4_port_mode == 2)
				seq_printf(s, " dport=%u-%u", r->l4_sp, r->l4_dp);
			if (r->has_dscp)
				seq_printf(s, " dscp=%u", r->dscp);
			if (r->has_vid)
				seq_printf(s, " vid=%u", r->vid);
			if (r->has_lspid)
				seq_printf(s, " lspid=%u", r->lspid);
			if (r->has_mac_sa)
				seq_printf(s, " mac_sa=%pM", r->mac_sa);

			seq_printf(s, " action=%s", cls_act_name(r->action));
			if (r->action == CLS_ACT_REDIRECT)
				seq_printf(s, " ldpid=%u deepq=%u continue=%u",
					   r->ldpid, r->deepq, r->continue_hash);
			if (r->set_cos)
				seq_printf(s, " set_cos=%u", r->cos);
			if (r->set_dscp)
				seq_printf(s, " set_dscp=%u", r->new_dscp);
			if (r->set_pol1)
				seq_printf(s, " pol1=%u", r->pol1_id);
			if (r->set_pol2)
				seq_printf(s, " pol2=%u", r->pol2_id);
			if (r->set_pol3)
				seq_printf(s, " pol3=%u", r->pol3_id);
			if (r->set_mirror)
				seq_puts(s, " mirror=1");
			if (r->set_dmac)
				seq_printf(s, " dmac=%pM", r->dmac);
			if (r->set_smac)
				seq_printf(s, " smac=%pM", r->smac);
			seq_putc(s, '\n');
		}
	}
	for (slot = 0; slot < RTL_FE_CLS_PORT_POL3_SLOTS; slot++) {
		if (!st->port_pol3_slot[slot])
			continue;
		seq_printf(s, "port_pol3 profile=lan hw_row=%u lspid=%u pol3=%u rslt=2 pri=0\n",
			   cls_port_pol3_hw_row(slot), slot,
			   st->port_pol3_slot[slot]);
	}
	mutex_unlock(&fe->lock);
	return 0;
}

static ssize_t rtl_fe_cls_write(struct file *file, const char __user *ubuf,
				size_t count, loff_t *ppos)
{
	struct seq_file *s = file->private_data;
	struct rtl_fe *fe = s->private;
	char *buf, *cursor, *cmd;
	int ret;

	if (!fe->cls)
		return -ENODEV;
	if (!count || count > 512)
		return -EINVAL;

	buf = memdup_user_nul(ubuf, count);
	if (IS_ERR(buf))
		return PTR_ERR(buf);

	cursor = buf;
	cmd = strsep(&cursor, " \t\r\n");
	if (!cmd || !*cmd) {
		ret = -EINVAL;
		goto out;
	}

	if (!strcmp(cmd, "add")) {
		ret = cls_cmd_add(fe, cursor);
	} else if (!strcmp(cmd, "del")) {
		char *p_tok = strsep(&cursor, " \t\r\n");
		char *s_tok = strsep(&cursor, " \t\r\n");
		unsigned int prof, slot;

		if (!p_tok || !s_tok) {
			ret = -EINVAL;
			goto out;
		}
		if (!strcmp(p_tok, "wan") || !strcmp(p_tok, "0"))
			prof = 0;
		else if (!strcmp(p_tok, "lan") || !strcmp(p_tok, "1"))
			prof = 1;
		else {
			ret = -EINVAL;
			goto out;
		}
		if (kstrtouint(s_tok, 0, &slot)) {
			ret = -EINVAL;
			goto out;
		}
		mutex_lock(&fe->lock);
		ret = cls_hw_remove_locked(fe, prof, slot);
		mutex_unlock(&fe->lock);
	} else if (!strcmp(cmd, "flush")) {
		char *which = strsep(&cursor, " \t\r\n");

		ret = cls_cmd_flush(fe, which);
	} else {
		ret = -EINVAL;
	}

out:
	kfree(buf);
	return ret ? ret : count;
}

static int rtl_fe_cls_open(struct inode *inode, struct file *file)
{
	return single_open(file, rtl_fe_cls_show, inode->i_private);
}

static const struct file_operations rtl_fe_cls_fops = {
	.owner = THIS_MODULE,
	.open = rtl_fe_cls_open,
	.read = seq_read,
	.write = rtl_fe_cls_write,
	.llseek = seq_lseek,
	.release = single_release,
};

/*
 * Install or clear a pure-POL3 CLS catch-all pair (rslt_type=2, pri=0, FULL
 * key matching only physical lspid) in the reserved LAN rows 242..255.
 * Because FIB2 sets only Group 22 (POL23_VLD/POL3_EN/POL3_ID) and leaves
 * dpid/stage2/t2_ctrl/pol1/cos/dscp unset, rslt_type=2 merges cleanly with
 * default FIB (0), user CLS (1), and tunnel decap/override (3), ensuring
 * L3FE-miss / CPU-trapped frames from a policed Ethernet port also hit POL3.
 */
static int cls_port_pol3_write_locked(struct rtl_fe *fe, unsigned int port_id,
				      u8 pol3_slot)
{
	struct rtl_fe_cls_rule r = {
		.profile = 1,
		.key_type = CLS_KEY_TYPE_FULL,
		.pri = 0,
		.rslt_type = 2,
		.l4_port_mode = 7,
		.has_lspid = true,
		.lspid = port_id,
	};
	u32 even[RTL_FE_CLS_KEY_WORDS], odd[RTL_FE_CLS_KEY_WORDS];
	u32 zero[RTL_FE_CLS_KEY_WORDS] = { 0 };
	u32 fib[RTL_FE_CLASSIFIER_WORDS * 2] = { 0 };
	unsigned int row = cls_port_pol3_hw_row(port_id);
	unsigned int fib_idx = rtl_fe_cls_dual_fib_index(row);
	int ret;

	cls_pack_full(even, odd, &r);
	cls_bits_set(fib, CLS_FIB2_POL23_VLD_BIT, 1, 1);
	cls_bits_set(fib, CLS_FIB2_POL3_EN_BIT, 1, 1);
	cls_bits_set(fib, CLS_FIB2_POL3_ID_BIT, 6, pol3_slot & 0x3f);
	cls_bits_set(fib, CLS_FIB2_MODE_BIT, 3, CLS_FIB2_MODE_VAL);

	ret = rtl_fe_classifier_write(fe, fib_idx, fib);
	if (ret)
		return ret;
	ret = rtl_fe_classifier_write(fe, fib_idx + 1,
				      fib + RTL_FE_CLASSIFIER_WORDS);
	if (ret)
		return ret;
	ret = rtl_fe_cls_key_write(fe, row + 1, odd);
	if (ret)
		return ret;
	ret = rtl_fe_cls_key_write(fe, row, even);
	if (ret) {
		rtl_fe_cls_key_write(fe, row + 1, zero);
		return ret;
	}
	return 0;
}

int rtl_fe_cls_port_pol3_sync_locked(struct rtl_fe *fe)
{
	struct rtl_fe_cls_state *st;
	unsigned int port_id;
	int ret = 0;

	if (!fe || !fe->cls || !fe->te)
		return 0;
	st = fe->cls;

	for (port_id = 0; port_id < RTL_FE_CLS_PORT_POL3_SLOTS; port_id++) {
		u8 want_slot = 0;
		int err;

		if (!rtl_te_port_pol3_slot(fe->te, port_id, &want_slot)) {
			if (st->port_pol3_slot[port_id] == want_slot)
				continue;
			err = cls_port_pol3_write_locked(fe, port_id,
							 want_slot);
		} else {
			if (!st->port_pol3_slot[port_id])
				continue;
			err = rtl_fe_cls_clear_pair(fe,
						    cls_port_pol3_hw_row(port_id));
			want_slot = 0;
		}
		if (err) {
			if (!ret)
				ret = err;
			continue;
		}
		st->port_pol3_slot[port_id] = want_slot;
	}
	return ret;
}

void rtl_fe_cls_port_pol3_clear_locked(struct rtl_fe *fe)
{
	struct rtl_fe_cls_state *st;
	unsigned int port_id;

	if (!fe || !fe->cls)
		return;
	st = fe->cls;

	for (port_id = 0; port_id < RTL_FE_CLS_PORT_POL3_SLOTS; port_id++) {
		if (!st->port_pol3_slot[port_id])
			continue;
		rtl_fe_cls_clear_pair(fe, cls_port_pol3_hw_row(port_id));
		st->port_pol3_slot[port_id] = 0;
	}
}

int rtl_fe_cls_init(struct rtl_fe *fe)
{
	fe->cls = kzalloc(sizeof(*fe->cls), GFP_KERNEL);
	return fe->cls ? 0 : -ENOMEM;
}

void rtl_fe_cls_exit(struct rtl_fe *fe)
{
	if (!fe->cls)
		return;
	cls_cmd_flush(fe, "all");
	mutex_lock(&fe->lock);
	rtl_fe_cls_port_pol3_clear_locked(fe);
	mutex_unlock(&fe->lock);
	kfree(fe->cls);
	fe->cls = NULL;
}

void rtl_fe_cls_debugfs_init(struct rtl_fe *fe)
{
	if (!fe->debugfs || !fe->cls)
		return;
	debugfs_create_file("cls", 0600, fe->debugfs, fe, &rtl_fe_cls_fops);
}
