// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * RTL9617C L2FE/L3FE Hardware Security, Special-Packet Guard, Storm Policers,
 * L2 CLE_IGR TCAM, and XGE6 802.1Qbb PFC controller.
 *
 * Register layouts and bitfields verified from OEM ca-ne.ko / ca-rtk.ko:
 *   - L2TE_POL_PKT_TYPE (0x2500..0x254c), L2TE_POL_AGR_FLOW (0x25b8..0x25e4),
 *     L2TE_PM (0x2f00 / 0x2f38, mem_id 0xa0+i / 0xc0+g)
 *   - L2FE_ARB_NON_KNOWN_POL_MAP (0x1624/0x1628) + ILPB.UNKWN_POL
 *   - L3TE_POL_PKT_TYPE (0x9090..0x90bc), L3TE_PM (0x973c, mem_id 0x320+i)
 *   - L2FE_PP_SPCL_PKT_CTRL (0x130c/0x1310), ARP filter (0x11d0[13], 0x1218/1c)
 *   - L3FE_PP_SPCL_PKT (0x3440/0x3444, 2 tables x 64 types)
 *   - L2FE CLE_IGR_KEY (0x1b0c..0x1b40) & CLE_IGR_FIB (0x1b44..0x1b58)
 */
#include <linux/bitfield.h>
#include <linux/debugfs.h>
#include <linux/etherdevice.h>
#include <linux/inet.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/unaligned.h>

#include "../rtl9617c_regs.h"
#include "ni.h"
#include "ni_l2_sec.h"

#define IND_BUSY		BIT(31)
#define IND_WRITE		BIT(30)
#define IND_POLL_MAX		4096u

#define POL_CFG_TYPE_MASK	GENMASK(2, 0)
#define POL_CFG_PPS_MODE	BIT(4)
#define POL_CFG_IPG_MASK	GENMASK(10, 6)

struct l2sec_storm_cfg {
	bool enabled;
	bool pps;
	u32 rate;	/* kbps (bps mode) or pps (pps mode) */
	u32 burst;	/* bytes or packets */
	u8 pol_id;
};

struct l2sec_cls_rule {
	bool active;
	bool has_mac_da;
	bool has_mac_sa;
	bool has_vid;
	bool has_ethtype;
	bool has_spcl;
	bool has_ip_sa;
	bool has_ip_da;
	bool has_proto;
	bool has_dport;
	bool has_sport;
	bool has_cos;
	bool has_pol;
	bool has_grp;
	u8 mac_da[ETH_ALEN];
	u8 mac_sa[ETH_ALEN];
	u16 vid;
	u16 ethtype;
	u8 ethtype_enc;
	u8 spcl_code;
	u32 ip_sa;
	u8 ip_sa_plen;
	u32 ip_da;
	u8 ip_da_plen;
	u8 proto;
	u16 dport;
	u16 sport;
	u8 action;	/* 0=drop, 1=trap, 2=permit */
	u8 cos;
	u16 pol_id;
	u8 grp_id;
};

static struct {
	struct mutex lock;
	bool inited;
	/* Per-LAN-port storm slots: ports 0..4 & 6 -> up to 3 flood types (1..3) */
	struct l2sec_storm_cfg l2_storm[7][4];
	struct l2sec_storm_cfg l3_storm[8];
	struct l2sec_storm_cfg agr_storm[8];
	struct l2sec_cls_rule cls_rules[32];
	u16 ethtype_map[32];
} l2sec;

static int ind_wait(struct rtl9617c_ni *ni, u32 acc_reg)
{
	unsigned int i;

	for (i = 0; i < IND_POLL_MAX; i++) {
		if (!(rtl_ni_read(ni, acc_reg) & IND_BUSY))
			return 0;
		cpu_relax();
	}
	return -ETIMEDOUT;
}

/* ------------------------------------------------------------------------- */
/* Policer profile encoder (divisor = 1000 for L2TE & L3TE pkt_type/agr)     */
/* ------------------------------------------------------------------------- */
static void encode_pol_profile(u32 rate, bool pps, u32 burst_units,
			       u32 *d0, u32 *d1, u32 *d2)
{
	u32 rate_m = min_t(u32, rate / 1000u, 0xffffu);
	u32 rate_k = min_t(u32, rate % 1000u, 0x3ffu);
	u32 min_bs = pps ? max_t(u32, 1u, (rate_m + 1u) >> 2)
			 : max_t(u32, 1u, (rate_m + 511u) >> 9);
	u32 bs = clamp_t(u32, burst_units ? DIV_ROUND_UP(burst_units, 256u) : min_bs * 2u,
			 min_bs, 0xfffu);

	*d0 = (rate_k & 0x3ffu) | ((rate_m & 0xffffu) << 10) | ((bs & 0x3fu) << 26);
	*d1 = ((bs >> 6) & 0x3fu) | ((rate_k & 0x3ffu) << 6) | ((rate_m & 0xffffu) << 16);
	*d2 = bs & 0xfffu;
}

static int l2te_write_policer(struct rtl9617c_ni *ni, u32 cfg_reg,
			      u32 acc_reg, u32 d2_reg, u32 d1_reg, u32 d0_reg,
			      u8 idx, bool enable, u32 rate, bool pps, u32 burst)
{
	u32 d0, d1, d2;
	int ret;

	ret = ind_wait(ni, acc_reg);
	if (ret)
		return ret;

	if (enable && rate > 0) {
		encode_pol_profile(rate, pps, burst, &d0, &d1, &d2);
		rtl_ni_write(ni, d0_reg, d0);
		rtl_ni_write(ni, d1_reg, d1);
		rtl_ni_write(ni, d2_reg, d2);
		rtl_ni_write(ni, acc_reg, IND_BUSY | IND_WRITE | idx);
		ret = ind_wait(ni, acc_reg);
		if (ret)
			return ret;
	}

	rtl_ni_rmw(ni, cfg_reg,
		   POL_CFG_TYPE_MASK | POL_CFG_PPS_MODE | POL_CFG_IPG_MASK,
		   FIELD_PREP(POL_CFG_TYPE_MASK, (enable && rate > 0) ? 2u : 0u) |
		   (pps ? POL_CFG_PPS_MODE : 0u) |
		   FIELD_PREP(POL_CFG_IPG_MASK, 20u));
	return 0;
}

static int read_pm_counter(struct rtl9617c_ni *ni, u32 acc_reg, u32 data_base,
			   u32 mem_id, u32 *total_pkt, u32 *red_pkt,
			   u64 *total_bytes, u64 *red_bytes)
{
	u32 w[9];
	int i, ret;

	ret = ind_wait(ni, acc_reg);
	if (ret)
		return ret;

	rtl_ni_write(ni, acc_reg, IND_BUSY | (mem_id & 0xfffu));
	ret = ind_wait(ni, acc_reg);
	if (ret)
		return ret;

	/* data_base + 0x20 = w0 (total_pkt), down to data_base + 0x00 = w8 */
	for (i = 0; i < 9; i++)
		w[i] = rtl_ni_read(ni, data_base + (8 - i) * 4u);

	*total_pkt = w[0];
	*red_pkt = w[1];
	*total_bytes = (u64)w[4] | ((u64)(w[5] & 0xfu) << 32);
	*red_bytes = (u64)(w[5] >> 4) | ((u64)(w[6] & 0xffu) << 28);
	return 0;
}

static int l2fe_ilpb_set_unkwn_pol(struct rtl9617c_ni *ni, u8 lspid,
				   bool enable, u8 unkwn_idx)
{
	u32 d[5];
	int i, ret;

	ret = ind_wait(ni, RTL_L2FE_PP_ILPB_ACCESS);
	if (ret)
		return ret;
	rtl_ni_write(ni, RTL_L2FE_PP_ILPB_ACCESS, IND_BUSY | (lspid & 0x3fu));
	ret = ind_wait(ni, RTL_L2FE_PP_ILPB_ACCESS);
	if (ret)
		return ret;

	for (i = 0; i < 5; i++)
		d[i] = rtl_ni_read(ni, RTL_L2FE_PP_ILPB_DATA(i));

	d[3] = (d[3] & ~RTL_L2FE_ILPB_D3_UNKWN_POL_IDX) |
	       FIELD_PREP(RTL_L2FE_ILPB_D3_UNKWN_POL_IDX, unkwn_idx & 7u);
	if (enable)
		d[4] |= RTL_L2FE_ILPB_D4_UNKWN_POL_MODE;
	else
		d[4] &= ~RTL_L2FE_ILPB_D4_UNKWN_POL_MODE;

	for (i = 0; i < 5; i++)
		rtl_ni_write(ni, RTL_L2FE_PP_ILPB_DATA(i), d[i]);
	rtl_ni_write(ni, RTL_L2FE_PP_ILPB_ACCESS,
		     IND_BUSY | IND_WRITE | (lspid & 0x3fu));
	return ind_wait(ni, RTL_L2FE_PP_ILPB_ACCESS);
}

static int l2fe_arb_non_known_map_set(struct rtl9617c_ni *ni, u8 unkwn_idx,
				      u8 fwd_type, u8 pol_id)
{
	u32 idx = ((unkwn_idx & 7u) << 2) | (fwd_type & 3u);
	int ret;

	ret = ind_wait(ni, L2FE_ARB_NON_KNOWN_POL_ACC);
	if (ret)
		return ret;
	rtl_ni_write(ni, L2FE_ARB_NON_KNOWN_POL_DATA, pol_id & 0xfu);
	rtl_ni_write(ni, L2FE_ARB_NON_KNOWN_POL_ACC, IND_BUSY | IND_WRITE | idx);
	return ind_wait(ni, L2FE_ARB_NON_KNOWN_POL_ACC);
}

/* Deterministic L2TE pkt_type slot (0..14; slot 15 is OEM unlimited default):
 * 15 slots = 5 ports x 3 flood types (UUC, UMC, BC).
 * - PT1500-H10 (ports 1,2,3,6): map {0,1,2,3,6}
 * - TYFZA1 FTTR (ports 0,1,2,4,6): map {0,1,2,4,6}
 * - Boards without XGE6 (4GE: 0..3 / 0,1,2,4): map {0..4}
 */
static int l2_port_to_unkwn_idx(unsigned int port)
{
	if (port <= 4)
		return (int)port;
	if (port == 6)
		return 5;
	return -EINVAL;
}

static int l2_storm_slot_id(struct rtl9617c_ni *ni, unsigned int port,
			    unsigned int fwd_type)
{
	static const s8 pslot_p6[7] = { 4, 0, 1, 2, -1, -1, 3 };
	static const s8 pslot_p4_p6[7] = { 0, 1, 2, -1, 4, -1, 3 };
	static const s8 pslot_ge[7] = { 0, 1, 2, 3, 4, -1, -1 };
	const s8 *pslot;

	if (ni->ports[RTL_NI_PORT_P6])
		pslot = (ni->ports[4] && !ni->ports[3]) ? pslot_p4_p6 : pslot_p6;
	else
		pslot = pslot_ge;

	if (port > 6 || pslot[port] < 0 || fwd_type < 1 || fwd_type > 3)
		return -EINVAL;
	return pslot[port] * 3 + (int)(fwd_type - 1);
}

/* ------------------------------------------------------------------------- */
/* debugfs: /sys/kernel/debug/rtl9617c_te/storm                              */
/* ------------------------------------------------------------------------- */
static int storm_show(struct seq_file *s, void *unused)
{
	struct rtl9617c_ni *ni = s->private;
	bool bypass_l2fe = !!(ni->fe);
	u32 l2_glb, l2_pm_ctrl;
	unsigned int p, f, i;

	mutex_lock(&l2sec.lock);
	l2_glb = rtl_ni_read(ni, L2TE_GLB_CTRL);
	l2_pm_ctrl = rtl_ni_read(ni, L2TE_PM_CTRL);

	seq_printf(s, "storm: bypass_l2fe=%u l2te_pol_en=%u l2te_pm_en=%u\n",
		   bypass_l2fe ? 1u : 0u,
		   !!(l2_glb & L2TE_GLB_POLICER_ENA),
		   !(l2_pm_ctrl & L2TE_PM_CTRL_DISABLE));

	seq_puts(s, "l2_storm:\n");
	for (p = 0; p <= 6; p++) {
		static const char *const fname[4] = { "mc_uc", "uuc", "umc", "bc" };

		for (f = 1; f <= 3; f++) {
			struct l2sec_storm_cfg *c = &l2sec.l2_storm[p][f];
			u32 tot = 0, red = 0;
			u64 tb = 0, rb = 0;

			if (!c->enabled)
				continue;
			read_pm_counter(ni, L2TE_PM_ACC, L2TE_PM_DATA_BASE,
					L2TE_PM_MEM_PKT_TYPE(c->pol_id),
					&tot, &red, &tb, &rb);
			seq_printf(s, "  port=%u type=%s slot=%u rate=%u mode=%s burst=%u total_pkt=%u drop_pkt=%u drop_bytes=%llu\n",
				   p, fname[f], c->pol_id, c->rate,
				   c->pps ? "pps" : "bps", c->burst,
				   tot, red, rb);
		}
	}

	seq_puts(s, "l3_storm:\n");
	for (i = 0; i < 8; i++) {
		struct l2sec_storm_cfg *c = &l2sec.l3_storm[i];
		u32 tot = 0, red = 0;
		u64 tb = 0, rb = 0;

		if (!c->enabled)
			continue;
		read_pm_counter(ni, L3TE_PM_ACC, L3TE_PM_DATA_BASE,
				L3TE_PM_MEM_PKT_TYPE(i),
				&tot, &red, &tb, &rb);
		seq_printf(s, "  slot=%u rate=%u mode=%s burst=%u total_pkt=%u drop_pkt=%u drop_bytes=%llu\n",
			   i, c->rate, c->pps ? "pps" : "bps", c->burst,
			   tot, red, rb);
	}

	seq_puts(s, "agr_storm:\n");
	for (i = 0; i < 8; i++) {
		struct l2sec_storm_cfg *c = &l2sec.agr_storm[i];
		u32 tot = 0, red = 0;
		u64 tb = 0, rb = 0;

		if (!c->enabled)
			continue;
		read_pm_counter(ni, L2TE_PM_ACC, L2TE_PM_DATA_BASE,
				L2TE_PM_MEM_AGR_FLOW(i),
				&tot, &red, &tb, &rb);
		seq_printf(s, "  grp=%u rate=%u mode=%s burst=%u total_pkt=%u drop_pkt=%u drop_bytes=%llu\n",
			   i, c->rate, c->pps ? "pps" : "bps", c->burst,
			   tot, red, rb);
	}

	mutex_unlock(&l2sec.lock);
	return 0;
}

static int parse_fwd_type(const char *tok)
{
	if (!strcmp(tok, "uuc") || !strcmp(tok, "dlf"))
		return L2FE_FWD_TYPE_UUC;
	if (!strcmp(tok, "umc"))
		return L2FE_FWD_TYPE_UMC;
	if (!strcmp(tok, "bc") || !strcmp(tok, "bcast"))
		return L2FE_FWD_TYPE_BC;
	return -EINVAL;
}

static ssize_t storm_write(struct file *file, const char __user *ubuf,
			   size_t count, loff_t *ppos)
{
	struct rtl9617c_ni *ni = file->f_inode->i_private;
	char buf[160];
	char *p, *cmd;
	int ret = 0;

	if (count == 0 || count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	strim(buf);
	p = buf;
	cmd = strsep(&p, " \t");
	if (!cmd)
		return -EINVAL;

	mutex_lock(&l2sec.lock);
	/* Ensure L2TE policer & PM counters are active (PM bit 7 is active-low) */
	rtl_ni_rmw(ni, L2TE_GLB_CTRL, 0, L2TE_GLB_POLICER_ENA);
	rtl_ni_rmw(ni, L2TE_PM_CTRL, L2TE_PM_CTRL_DISABLE, 0);

	if (!strcmp(cmd, "l2")) {
		char *op = strsep(&p, " \t");
		char *t_port = strsep(&p, " \t");
		char *t_type = strsep(&p, " \t");
		unsigned int port, rate = 0, burst = 0;
		bool pps = true;
		int ftype, uidx, slot;

		if (!op || !t_port || !t_type || kstrtouint(t_port, 0, &port)) {
			ret = -EINVAL;
			goto out;
		}
		ftype = parse_fwd_type(t_type);
		uidx = l2_port_to_unkwn_idx(port);
		slot = l2_storm_slot_id(ni, port, (unsigned int)ftype);
		if (ftype < 0 || uidx < 0 || slot < 0) {
			ret = -EINVAL;
			goto out;
		}
		if (!strcmp(op, "set")) {
			char *t_rate = strsep(&p, " \t");
			char *t_mode = strsep(&p, " \t");
			char *t_burst = strsep(&p, " \t");

			if (!t_rate || kstrtouint(t_rate, 0, &rate) || rate == 0) {
				ret = -EINVAL;
				goto out;
			}
			if (t_mode && !strcmp(t_mode, "bps"))
				pps = false;
			if (t_burst && kstrtouint(t_burst, 0, &burst)) {
				ret = -EINVAL;
				goto out;
			}

			ret = l2te_write_policer(ni, L2TE_POL_PKT_TYPE_CFG(slot),
						 L2TE_POL_PKT_TYPE_ACC,
						 L2TE_POL_PKT_TYPE_DATA2,
						 L2TE_POL_PKT_TYPE_DATA1,
						 L2TE_POL_PKT_TYPE_DATA0,
						 (u8)slot, true, rate, pps, burst);
			if (!ret)
				ret = l2fe_arb_non_known_map_set(ni, (u8)uidx,
								 (u8)ftype, (u8)slot);
			if (!ret)
				ret = l2fe_ilpb_set_unkwn_pol(ni, (u8)port, true, (u8)uidx);
			if (!ret) {
				l2sec.l2_storm[port][ftype] = (struct l2sec_storm_cfg){
					.enabled = true,
					.pps = pps,
					.rate = rate,
					.burst = burst,
					.pol_id = (u8)slot,
				};
			}
		} else if (!strcmp(op, "clear")) {
			ret = l2fe_arb_non_known_map_set(ni, (u8)uidx, (u8)ftype, 15u);
			if (!ret)
				ret = l2te_write_policer(ni, L2TE_POL_PKT_TYPE_CFG(slot),
							 L2TE_POL_PKT_TYPE_ACC,
							 L2TE_POL_PKT_TYPE_DATA2,
							 L2TE_POL_PKT_TYPE_DATA1,
							 L2TE_POL_PKT_TYPE_DATA0,
							 (u8)slot, false, 0, true, 0);
			if (!ret) {
				bool any = false;
				int k;

				l2sec.l2_storm[port][ftype].enabled = false;
				for (k = 1; k <= 3; k++)
					any |= l2sec.l2_storm[port][k].enabled;
				if (!any)
					l2fe_ilpb_set_unkwn_pol(ni, (u8)port, false, (u8)uidx);
			}
		} else {
			ret = -EINVAL;
		}
	} else if (!strcmp(cmd, "l3")) {
		char *op = strsep(&p, " \t");
		char *t_slot = strsep(&p, " \t");
		unsigned int slot, rate = 0, burst = 0;
		bool pps = true;

		if (!op || !t_slot || kstrtouint(t_slot, 0, &slot) || slot >= 8) {
			ret = -EINVAL;
			goto out;
		}
		if (!strcmp(op, "set")) {
			char *t_rate = strsep(&p, " \t");
			char *t_mode = strsep(&p, " \t");
			char *t_burst = strsep(&p, " \t");

			if (!t_rate || kstrtouint(t_rate, 0, &rate) || rate == 0) {
				ret = -EINVAL;
				goto out;
			}
			if (t_mode && !strcmp(t_mode, "bps"))
				pps = false;
			if (t_burst && kstrtouint(t_burst, 0, &burst)) {
				ret = -EINVAL;
				goto out;
			}

			ret = l2te_write_policer(ni, L3TE_POL_PKT_TYPE_CFG(slot),
						 L3TE_POL_PKT_TYPE_ACC,
						 L3TE_POL_PKT_TYPE_DATA2,
						 L3TE_POL_PKT_TYPE_DATA1,
						 L3TE_POL_PKT_TYPE_DATA0,
						 (u8)slot, true, rate, pps, burst);
			if (!ret)
				l2sec.l3_storm[slot] = (struct l2sec_storm_cfg){
					.enabled = true, .pps = pps,
					.rate = rate, .burst = burst, .pol_id = (u8)slot,
				};
		} else if (!strcmp(op, "clear")) {
			ret = l2te_write_policer(ni, L3TE_POL_PKT_TYPE_CFG(slot),
						 L3TE_POL_PKT_TYPE_ACC,
						 L3TE_POL_PKT_TYPE_DATA2,
						 L3TE_POL_PKT_TYPE_DATA1,
						 L3TE_POL_PKT_TYPE_DATA0,
						 (u8)slot, false, 0, true, 0);
			if (!ret)
				l2sec.l3_storm[slot].enabled = false;
		} else {
			ret = -EINVAL;
		}
	} else if (!strcmp(cmd, "agr")) {
		char *op = strsep(&p, " \t");
		char *t_grp = strsep(&p, " \t");
		unsigned int grp, rate = 0, burst = 0;
		bool pps = true;

		if (!op || !t_grp || kstrtouint(t_grp, 0, &grp) || grp >= 8) {
			ret = -EINVAL;
			goto out;
		}
		if (!strcmp(op, "set")) {
			char *t_rate = strsep(&p, " \t");
			char *t_mode = strsep(&p, " \t");
			char *t_burst = strsep(&p, " \t");

			if (!t_rate || kstrtouint(t_rate, 0, &rate) || rate == 0) {
				ret = -EINVAL;
				goto out;
			}
			if (t_mode && !strcmp(t_mode, "bps"))
				pps = false;
			if (t_burst && kstrtouint(t_burst, 0, &burst)) {
				ret = -EINVAL;
				goto out;
			}

			ret = l2te_write_policer(ni, L2TE_POL_AGR_FLOW_CFG(grp),
						 L2TE_POL_AGR_FLOW_ACC,
						 L2TE_POL_AGR_FLOW_DATA2,
						 L2TE_POL_AGR_FLOW_DATA1,
						 L2TE_POL_AGR_FLOW_DATA0,
						 (u8)grp, true, rate, pps, burst);
			if (!ret)
				l2sec.agr_storm[grp] = (struct l2sec_storm_cfg){
					.enabled = true, .pps = pps,
					.rate = rate, .burst = burst, .pol_id = (u8)grp,
				};
		} else if (!strcmp(op, "clear")) {
			ret = l2te_write_policer(ni, L2TE_POL_AGR_FLOW_CFG(grp),
						 L2TE_POL_AGR_FLOW_ACC,
						 L2TE_POL_AGR_FLOW_DATA2,
						 L2TE_POL_AGR_FLOW_DATA1,
						 L2TE_POL_AGR_FLOW_DATA0,
						 (u8)grp, false, 0, true, 0);
			if (!ret)
				l2sec.agr_storm[grp].enabled = false;
		} else {
			ret = -EINVAL;
		}
	} else if (!strcmp(cmd, "reset")) {
		unsigned int i, port, f;

		for (port = 0; port <= 6; port++) {
			int uidx = l2_port_to_unkwn_idx(port);

			if (uidx < 0)
				continue;
			for (f = 1; f <= 3; f++) {
				int slot = l2_storm_slot_id(ni, port, f);

				if (slot >= 0 && l2sec.l2_storm[port][f].enabled) {
					l2fe_arb_non_known_map_set(ni, (u8)uidx, (u8)f, 15u);
					l2te_write_policer(ni, L2TE_POL_PKT_TYPE_CFG(slot),
							   L2TE_POL_PKT_TYPE_ACC,
							   L2TE_POL_PKT_TYPE_DATA2,
							   L2TE_POL_PKT_TYPE_DATA1,
							   L2TE_POL_PKT_TYPE_DATA0,
							   (u8)slot, false, 0, true, 0);
					l2sec.l2_storm[port][f].enabled = false;
				}
			}
			l2fe_ilpb_set_unkwn_pol(ni, (u8)port, false, (u8)uidx);
		}
		for (i = 0; i < 8; i++) {
			if (l2sec.l3_storm[i].enabled) {
				l2te_write_policer(ni, L3TE_POL_PKT_TYPE_CFG(i),
						   L3TE_POL_PKT_TYPE_ACC,
						   L3TE_POL_PKT_TYPE_DATA2,
						   L3TE_POL_PKT_TYPE_DATA1,
						   L3TE_POL_PKT_TYPE_DATA0,
						   (u8)i, false, 0, true, 0);
				l2sec.l3_storm[i].enabled = false;
			}
			if (l2sec.agr_storm[i].enabled) {
				l2te_write_policer(ni, L2TE_POL_AGR_FLOW_CFG(i),
						   L2TE_POL_AGR_FLOW_ACC,
						   L2TE_POL_AGR_FLOW_DATA2,
						   L2TE_POL_AGR_FLOW_DATA1,
						   L2TE_POL_AGR_FLOW_DATA0,
						   (u8)i, false, 0, true, 0);
				l2sec.agr_storm[i].enabled = false;
			}
		}
	} else {
		ret = -EINVAL;
	}

out:
	mutex_unlock(&l2sec.lock);
	return ret ? ret : (ssize_t)count;
}

static int storm_open(struct inode *inode, struct file *file)
{
	return single_open(file, storm_show, inode->i_private);
}

static const struct file_operations rtl_l2sec_storm_fops = {
	.owner = THIS_MODULE,
	.open = storm_open,
	.read = seq_read,
	.write = storm_write,
	.llseek = seq_lseek,
	.release = single_release,
};

/* ------------------------------------------------------------------------- */
/* debugfs: /sys/kernel/debug/rtl9617c_te/specpkt                            */
/* ------------------------------------------------------------------------- */
static int l2_specpkt_read(struct rtl9617c_ni *ni, u8 spb, u8 type, u32 *val)
{
	u32 idx = ((spb & 7u) << 5) | (type & 0x1fu);
	int ret;

	ret = ind_wait(ni, L2FE_PP_SPCL_PKT_CTRL_ACC);
	if (ret)
		return ret;
	rtl_ni_write(ni, L2FE_PP_SPCL_PKT_CTRL_ACC, IND_BUSY | idx);
	ret = ind_wait(ni, L2FE_PP_SPCL_PKT_CTRL_ACC);
	if (ret)
		return ret;
	*val = rtl_ni_read(ni, L2FE_PP_SPCL_PKT_CTRL_DATA);
	return 0;
}

static int l2_specpkt_write(struct rtl9617c_ni *ni, u8 spb, u8 type, u32 val)
{
	u32 idx = ((spb & 7u) << 5) | (type & 0x1fu);
	int ret;

	ret = ind_wait(ni, L2FE_PP_SPCL_PKT_CTRL_ACC);
	if (ret)
		return ret;
	rtl_ni_write(ni, L2FE_PP_SPCL_PKT_CTRL_DATA, val);
	rtl_ni_write(ni, L2FE_PP_SPCL_PKT_CTRL_ACC, IND_BUSY | IND_WRITE | idx);
	return ind_wait(ni, L2FE_PP_SPCL_PKT_CTRL_ACC);
}

static int l3_specpkt_read(struct rtl9617c_ni *ni, u8 tbl, u8 type, u32 *val)
{
	u32 idx = ((tbl & 1u) << 6) | (type & 0x3fu);
	int ret;

	ret = ind_wait(ni, L3FE_PP_SPCL_PKT_ACC);
	if (ret)
		return ret;
	rtl_ni_write(ni, L3FE_PP_SPCL_PKT_ACC, IND_BUSY | idx);
	ret = ind_wait(ni, L3FE_PP_SPCL_PKT_ACC);
	if (ret)
		return ret;
	*val = rtl_ni_read(ni, L3FE_PP_SPCL_PKT_DATA);
	return 0;
}

static int l3_specpkt_write(struct rtl9617c_ni *ni, u8 tbl, u8 type, u32 val)
{
	u32 idx = ((tbl & 1u) << 6) | (type & 0x3fu);
	int ret;

	ret = ind_wait(ni, L3FE_PP_SPCL_PKT_ACC);
	if (ret)
		return ret;
	rtl_ni_write(ni, L3FE_PP_SPCL_PKT_DATA, val);
	rtl_ni_write(ni, L3FE_PP_SPCL_PKT_ACC, IND_BUSY | IND_WRITE | idx);
	return ind_wait(ni, L3FE_PP_SPCL_PKT_ACC);
}

static int specpkt_show(struct seq_file *s, void *unused)
{
	struct rtl9617c_ni *ni = s->private;
	u32 det, cap, arp_ip, arp_msk;
	u32 val;
	unsigned int spb, t, tbl;

	mutex_lock(&l2sec.lock);
	det = rtl_ni_read(ni, L2FE_PP_PARSER_CTRL);
	cap = rtl_ni_read(ni, L2FE_PP_SPCL_PKT_CAPTURE) & 0x1fu;
	arp_ip = rtl_ni_read(ni, L2FE_PP_ARP_FILTER_ADDR);
	arp_msk = rtl_ni_read(ni, L2FE_PP_ARP_FILTER_MSK);

	seq_printf(s, "specpkt: arp_filter=%u arp_ip=%pI4h arp_mask=%pI4h last_l2_type=%u det_ctrl=0x%08x\n",
		   !(det & L2FE_PP_PARSER_ARP_FILTER_DIS),
		   &arp_ip, &arp_msk, cap, det);

	seq_puts(s, "l2_spcl:\n");
	for (spb = 1; spb <= 6; spb++) {
		for (t = 1; t < 32; t++) {
			if (l2_specpkt_read(ni, (u8)spb, (u8)t, &val))
				continue;
			if (!val)
				continue;
			seq_printf(s, "  spb=%u type=%u spcl_fwd=%u ldpid=0x%02x cos=%u flow_en=%u grp_en=%u flowid=%u raw=0x%08x\n",
				   spb, t,
				   !!(val & BIT(29)),
				   (val >> 23) & 0x3fu,
				   (val >> 20) & 7u,
				   !!(val & BIT(18)),
				   !!(val & BIT(5)),
				   (val >> 6) & 0xfffu,
				   val);
		}
	}

	seq_puts(s, "l3_spcl:\n");
	for (tbl = 0; tbl < 2; tbl++) {
		for (t = 0; t < 64; t++) {
			if (l3_specpkt_read(ni, (u8)tbl, (u8)t, &val))
				continue;
			if (!(val & BIT(27)))
				continue;
			seq_printf(s, "  tbl=%u type=%u en=1 ldpid=0x%02x cos=%u pol_sel=%u pol_id=%u grp_pol=%u no_drop=%u mrr=%u/%u raw=0x%08x\n",
				   tbl, t,
				   (val >> 21) & 0x3fu,
				   (val >> 18) & 7u,
				   (val >> 16) & 3u,
				   (val >> 7) & 0x1ffu,
				   (val >> 4) & 7u,
				   !!(val & BIT(2)),
				   !!(val & BIT(1)),
				   !!(val & BIT(0)),
				   val);
		}
	}

	mutex_unlock(&l2sec.lock);
	return 0;
}

static ssize_t specpkt_write(struct file *file, const char __user *ubuf,
			     size_t count, loff_t *ppos)
{
	struct rtl9617c_ni *ni = file->f_inode->i_private;
	char buf[160];
	char *p, *cmd;
	int ret = 0;

	if (count == 0 || count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	strim(buf);
	p = buf;
	cmd = strsep(&p, " \t");
	if (!cmd)
		return -EINVAL;

	mutex_lock(&l2sec.lock);
	if (!strcmp(cmd, "l2")) {
		char *op = strsep(&p, " \t");
		char *t_spb = strsep(&p, " \t");
		char *t_type = strsep(&p, " \t");
		char *t_act = strsep(&p, " \t");
		char *t_cos = strsep(&p, " \t");
		char *t_agr = strsep(&p, " \t");
		unsigned int spb, type, cos = 0, agr = 0;
		u32 val = 0;

		if (!op || strcmp(op, "set") || !t_spb || !t_type || !t_act ||
		    kstrtouint(t_spb, 0, &spb) || kstrtouint(t_type, 0, &type)) {
			ret = -EINVAL;
			goto out;
		}
		/* Strictly isolate PON spb_idx 7 and OAM/MPCP/UDF0 types */
		if (spb < 1 || spb >= L2SEC_PON_SPB_IDX || type >= 32 ||
		    type == L2SEC_SPECPKT_EFM_OAM || type == L2SEC_SPECPKT_MPCP ||
		    type == L2SEC_SPECPKT_UDF0) {
			ret = -EPERM;
			goto out;
		}
		if ((t_cos && kstrtouint(t_cos, 0, &cos)) ||
		    (t_agr && kstrtouint(t_agr, 0, &agr))) {
			ret = -EINVAL;
			goto out;
		}

		if (!strcmp(t_act, "fwd")) {
			val = 0;
		} else if (!strcmp(t_act, "trap")) {
			val = BIT(29) | (0x10u << 23) | ((cos & 7u) << 20);
		} else if (!strcmp(t_act, "drop")) {
			val = BIT(29) | (L2SEC_BLACKHOLE_LDPID << 23);
		} else if (!strcmp(t_act, "limit")) {
			/* Keep normal forwarding while applying agr_flow policer */
			val = BIT(5) | (((agr & 7u) << 9) << 6) | ((cos & 7u) << 20);
		} else {
			ret = -EINVAL;
			goto out;
		}
		ret = l2_specpkt_write(ni, (u8)spb, (u8)type, val);
	} else if (!strcmp(cmd, "l3")) {
		char *op = strsep(&p, " \t");
		char *t_tbl = strsep(&p, " \t");
		char *t_type = strsep(&p, " \t");
		char *t_act = strsep(&p, " \t");
		char *t_ldpid = strsep(&p, " \t");
		char *t_cos = strsep(&p, " \t");
		char *t_pol = strsep(&p, " \t");
		char *t_grp = strsep(&p, " \t");
		char *t_mrr = strsep(&p, " \t");
		unsigned int tbl, type, ldpid = 0x10, cos = 0, pol = 0, grp = 0, mrr = 0;
		u32 val = 0;

		if (!op || strcmp(op, "set") || !t_tbl || !t_type || !t_act ||
		    kstrtouint(t_tbl, 0, &tbl) || kstrtouint(t_type, 0, &type) ||
		    tbl > 1 || type >= 64) {
			ret = -EINVAL;
			goto out;
		}
		if ((t_ldpid && kstrtouint(t_ldpid, 0, &ldpid)) ||
		    (t_cos && kstrtouint(t_cos, 0, &cos)) ||
		    (t_pol && kstrtouint(t_pol, 0, &pol)) ||
		    (t_grp && kstrtouint(t_grp, 0, &grp)) ||
		    (t_mrr && kstrtouint(t_mrr, 0, &mrr))) {
			ret = -EINVAL;
			goto out;
		}

		if (!strcmp(t_act, "off") || !strcmp(t_act, "fwd")) {
			val = 0;
		} else if (!strcmp(t_act, "trap")) {
			val = BIT(27) | ((ldpid & 0x3fu) << 21) | ((cos & 7u) << 18);
		} else if (!strcmp(t_act, "drop")) {
			val = BIT(27) | (L2SEC_BLACKHOLE_LDPID << 21);
		} else if (!strcmp(t_act, "limit")) {
			u32 psel = (pol > 0 ? 1u : 0u) | (grp > 0 ? 2u : 0u);

			val = BIT(27) | ((ldpid & 0x3fu) << 21) | ((cos & 7u) << 18) |
			      ((psel & 3u) << 16) | ((pol & 0x1ffu) << 7) |
			      ((grp & 7u) << 4);
		} else {
			ret = -EINVAL;
			goto out;
		}
		if (mrr && val)
			val |= BIT(1) | BIT(0);
		ret = l3_specpkt_write(ni, (u8)tbl, (u8)type, val);
	} else if (!strcmp(cmd, "arp_filter")) {
		char *mode = strsep(&p, " \t");
		char *t_ip = strsep(&p, " \t");
		char *t_msk = strsep(&p, " \t");

		if (!mode) {
			ret = -EINVAL;
			goto out;
		}
		if (!strcmp(mode, "off") || !strcmp(mode, "0")) {
			rtl_ni_rmw(ni, L2FE_PP_PARSER_CTRL, 0,
				   L2FE_PP_PARSER_ARP_FILTER_DIS);
		} else if (!strcmp(mode, "on") || !strcmp(mode, "1")) {
			u8 ip4[4], msk4[4];

			if (!t_ip || !t_msk ||
			    !in4_pton(t_ip, -1, ip4, -1, NULL) ||
			    !in4_pton(t_msk, -1, msk4, -1, NULL)) {
				ret = -EINVAL;
				goto out;
			}
			rtl_ni_write(ni, L2FE_PP_ARP_FILTER_ADDR, get_unaligned_be32(ip4));
			rtl_ni_write(ni, L2FE_PP_ARP_FILTER_MSK, get_unaligned_be32(msk4));
			rtl_ni_rmw(ni, L2FE_PP_PARSER_CTRL,
				   L2FE_PP_PARSER_ARP_FILTER_DIS, 0);
		} else {
			ret = -EINVAL;
		}
	} else {
		ret = -EINVAL;
	}

out:
	mutex_unlock(&l2sec.lock);
	return ret ? ret : (ssize_t)count;
}

static int specpkt_open(struct inode *inode, struct file *file)
{
	return single_open(file, specpkt_show, inode->i_private);
}

static const struct file_operations rtl_l2sec_specpkt_fops = {
	.owner = THIS_MODULE,
	.open = specpkt_open,
	.read = seq_read,
	.write = specpkt_write,
	.llseek = seq_lseek,
	.release = single_release,
};

/* ------------------------------------------------------------------------- */
/* debugfs: /sys/kernel/debug/rtl9617c_te/l2_cls (L2FE CLE_IGR TCAM 1..31)   */
/* ------------------------------------------------------------------------- */
static int l2_ethtype_encode_alloc(struct rtl9617c_ni *ni, u16 ethtype, u8 *out_enc)
{
	unsigned int i;
	int free_idx = -1, ret;

	for (i = 1; i < 31; i++) {
		if (l2sec.ethtype_map[i] == ethtype) {
			*out_enc = (u8)i;
			return 0;
		}
		if (free_idx < 0 && l2sec.ethtype_map[i] == 0)
			free_idx = (int)i;
	}
	if (free_idx < 0)
		return -ENOSPC;

	ret = ind_wait(ni, L2FE_PP_ETHTYPE_ENC_ACC);
	if (ret)
		return ret;
	rtl_ni_write(ni, L2FE_PP_ETHTYPE_ENC_DATA,
		     (((u32)ethtype) << 5) | ((u32)free_idx & 0x1fu));
	rtl_ni_write(ni, L2FE_PP_ETHTYPE_ENC_ACC,
		     IND_BUSY | IND_WRITE | ((u32)free_idx & 0x1fu));
	ret = ind_wait(ni, L2FE_PP_ETHTYPE_ENC_ACC);
	if (ret)
		return ret;
	l2sec.ethtype_map[free_idx] = ethtype;
	*out_enc = (u8)free_idx;
	return 0;
}

static int l2_cls_program_slot(struct rtl9617c_ni *ni, unsigned int slot,
			       const struct l2sec_cls_rule *r)
{
	u32 kw[13] = { 0 };
	u32 fw[5] = { 0 };
	u32 mac_ctrl = 3u, vlan_ctrl = 3u, ip_ctrl = 7u, l4_dst_ctrl = 3u, l4_src_ctrl = 3u;
	const u8 *da = r->has_mac_da ? r->mac_da : r->mac_sa;
	const u8 *sa = r->has_mac_sa ? r->mac_sa : r->mac_da;
	int i, ret;

	if (!r->active) {
		ret = ind_wait(ni, RTL_L2FE_CLE_IGR_KEY_ACCESS);
		if (ret)
			return ret;
		for (i = 0; i < 13; i++)
			rtl_ni_write(ni, RTL_L2FE_CLE_IGR_KEY_DATA(i), 0);
		rtl_ni_write(ni, RTL_L2FE_CLE_IGR_KEY_ACCESS,
			     IND_BUSY | IND_WRITE | (slot & 0x1fu));
		return ind_wait(ni, RTL_L2FE_CLE_IGR_KEY_ACCESS);
	}

	/*
	 * Use IPv4 full key (entry_type=0, is_ipv6=0) so every match dimension
	 * (MAC DA/SA, VLAN, EtherType, special_pkt_code, IP SA/DA, proto, ports)
	 * is available in a single TCAM slot.
	 * Active-low care bits: 1 = MASK/DON'T CARE, 0 = CARE/MATCH.
	 */
	kw[12] = BIT(11);	/* valid=1, entry_type=0, is_ipv6=0 */

	/* Default all active-low single-bit masks to 1 (don't care) */
	kw[11] = BIT(23) | BIT(21) | BIT(11) | BIT(8);
	kw[0] = BIT(21) | BIT(20) | BIT(19) | BIT(18) | BIT(17) | BIT(16) |
		BIT(5) | BIT(4) | (0xfu << 22);

	/* Range-mode dual-slot quirk: exact single MAC writes MAC to BOTH slots */
	if (r->has_mac_da && r->has_mac_sa)
		mac_ctrl = 0u;
	else if (r->has_mac_da)
		mac_ctrl = 1u;
	else if (r->has_mac_sa)
		mac_ctrl = 2u;

	if (mac_ctrl != 3u) {
		kw[11] |= da[0];
		kw[10] = ((u32)da[1] << 24) | ((u32)da[2] << 16) |
			 ((u32)da[3] << 8) | da[4];
		kw[9] = ((u32)da[5] << 24) | ((u32)sa[0] << 16) |
			((u32)sa[1] << 8) | sa[2];
		kw[8] = ((u32)sa[3] << 24) | ((u32)sa[4] << 16) |
			((u32)sa[5] << 8);
	}

	if (r->has_vid) {
		/* Exact top VID requires writing VID to both top & inner slots */
		vlan_ctrl = 1u;
		kw[8] |= (r->vid >> 4) & 0xffu;
		kw[7] |= ((u32)(r->vid & 0xfu) << 28) | ((u32)(r->vid & 0xfffu) << 15);
	}

	if (r->has_ethtype) {
		kw[7] |= ((u32)(r->ethtype_enc & 0x1fu) << 1);
		kw[0] &= ~BIT(5);
	}

	if (r->has_ip_da && r->has_ip_sa)
		ip_ctrl = 0u;
	else if (r->has_ip_da)
		ip_ctrl = 1u;
	else if (r->has_ip_sa)
		ip_ctrl = 2u;

	if (ip_ctrl != 7u) {
		u32 da_ip = r->has_ip_da ? r->ip_da : r->ip_sa;
		u32 sa_ip = r->has_ip_sa ? r->ip_sa : r->ip_da;

		kw[7] |= (da_ip >> 31) & 1u;
		kw[6] = ((da_ip & 0x7fffffffu) << 1) | ((sa_ip >> 31) & 1u);
		kw[5] = (sa_ip & 0x7fffffffu) << 1;
		kw[0] |= ((u32)(r->ip_sa_plen & 0x1fu) << 11) |
			 ((u32)(r->ip_da_plen & 0x1fu) << 6);
	}

	if (r->has_proto) {
		kw[5] |= (r->proto >> 7) & 1u;
		kw[4] |= ((u32)(r->proto & 0x7fu) << 25);
		kw[0] &= ~BIT(16);
	}

	if (r->has_dport) {
		l4_dst_ctrl = 1u;
		kw[4] |= ((u32)r->dport << 1) | ((r->dport >> 15) & 1u);
		kw[3] |= ((u32)(r->dport & 0x7fffu) << 17);
	}

	if (r->has_sport) {
		l4_src_ctrl = 1u;
		kw[3] |= ((u32)r->sport << 1) | ((r->sport >> 15) & 1u);
		kw[2] |= ((u32)(r->sport & 0x7fffu) << 17);
	}

	if (r->has_spcl) {
		kw[2] |= ((u32)(r->spcl_code & 0x1fu) << 9);
		kw[0] &= ~BIT(21);
	}

	/* dot1p_ctrl = 3 (don't care) */
	kw[1] = (mac_ctrl << 7) | (vlan_ctrl << 5) | (3u << 3) | (ip_ctrl & 7u);
	kw[0] |= (l4_dst_ctrl << 30) | (l4_src_ctrl << 28) | (3u << 26) | 7u;

	/* FIB Rule 0 (fw[4..2]) */
	fw[2] = FIELD_PREP(RTL_L2FE_CLE_FIB2_STP_MODE_0, 3u) |
		RTL_L2FE_CLE_FIB2_PERMIT_VLD_0;
	if (r->action == 0) {
		/* DROP */
	} else if (r->action == 1) {
		/* TRAP to CPU0 (0x10) */
		fw[2] |= RTL_L2FE_CLE_FIB2_PERMIT_0;
		fw[3] |= RTL_L2FE_CLE_FIB3_DP_VLD_0 |
			 FIELD_PREP(RTL_L2FE_CLE_FIB3_LDPID_0, 0x10u);
	} else {
		/* PERMIT */
		fw[2] |= RTL_L2FE_CLE_FIB2_PERMIT_0;
	}
	if (r->has_cos)
		fw[3] |= BIT(11) | ((u32)(r->cos & 7u) << 14);
	if (r->has_pol)
		fw[2] |= BIT(20) | ((u32)(r->pol_id & 0x1ffu) << 21);
	if (r->has_grp) {
		fw[2] |= BIT(19) | ((u32)(r->grp_id & 3u) << 30);
		fw[3] |= (r->grp_id >> 2) & 1u;
	}

	/* Write FIB first, then KEY */
	ret = ind_wait(ni, RTL_L2FE_CLE_IGR_FIB_ACCESS);
	if (ret)
		return ret;
	for (i = 0; i < 5; i++)
		rtl_ni_write(ni, RTL_L2FE_CLE_IGR_FIB_DATA(i), fw[i]);
	rtl_ni_write(ni, RTL_L2FE_CLE_IGR_FIB_ACCESS,
		     IND_BUSY | IND_WRITE | (slot & 0x1fu));
	ret = ind_wait(ni, RTL_L2FE_CLE_IGR_FIB_ACCESS);
	if (ret)
		return ret;

	ret = ind_wait(ni, RTL_L2FE_CLE_IGR_KEY_ACCESS);
	if (ret)
		return ret;
	for (i = 0; i < 13; i++)
		rtl_ni_write(ni, RTL_L2FE_CLE_IGR_KEY_DATA(i), kw[i]);
	rtl_ni_write(ni, RTL_L2FE_CLE_IGR_KEY_ACCESS,
		     IND_BUSY | IND_WRITE | (slot & 0x1fu));
	return ind_wait(ni, RTL_L2FE_CLE_IGR_KEY_ACCESS);
}

static int l2_cls_show(struct seq_file *s, void *unused)
{
	struct rtl9617c_ni *ni = s->private;
	unsigned int i;

	mutex_lock(&l2sec.lock);
	seq_printf(s, "l2_cls: bypass_l2fe=%u reserved_slot0=catchall slots=1..31\n",
		   ni->fe ? 1u : 0u);
	for (i = 1; i < 32; i++) {
		const struct l2sec_cls_rule *r = &l2sec.cls_rules[i];

		if (!r->active)
			continue;
		seq_printf(s, "  slot=%u action=%s",
			   i, r->action == 0 ? "drop" : (r->action == 1 ? "trap" : "permit"));
		if (r->has_mac_da)
			seq_printf(s, " mac_da=%pM", r->mac_da);
		if (r->has_mac_sa)
			seq_printf(s, " mac_sa=%pM", r->mac_sa);
		if (r->has_vid)
			seq_printf(s, " vid=%u", r->vid);
		if (r->has_ethtype)
			seq_printf(s, " ethtype=0x%04x", r->ethtype);
		if (r->has_spcl)
			seq_printf(s, " spcl=%u", r->spcl_code);
		if (r->has_ip_sa)
			seq_printf(s, " ip_sa=%pI4h/%u", &r->ip_sa, r->ip_sa_plen);
		if (r->has_ip_da)
			seq_printf(s, " ip_da=%pI4h/%u", &r->ip_da, r->ip_da_plen);
		if (r->has_proto)
			seq_printf(s, " proto=%u", r->proto);
		if (r->has_sport)
			seq_printf(s, " sport=%u", r->sport);
		if (r->has_dport)
			seq_printf(s, " dport=%u", r->dport);
		if (r->has_cos)
			seq_printf(s, " cos=%u", r->cos);
		if (r->has_pol)
			seq_printf(s, " pol=%u", r->pol_id);
		if (r->has_grp)
			seq_printf(s, " grp=%u", r->grp_id);
		seq_putc(s, '\n');
	}
	mutex_unlock(&l2sec.lock);
	return 0;
}

static ssize_t l2_cls_write(struct file *file, const char __user *ubuf,
			    size_t count, loff_t *ppos)
{
	struct rtl9617c_ni *ni = file->f_inode->i_private;
	char buf[256];
	char *p, *cmd;
	int ret = 0;

	if (count == 0 || count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	strim(buf);
	p = buf;
	cmd = strsep(&p, " \t");
	if (!cmd)
		return -EINVAL;

	mutex_lock(&l2sec.lock);
	if (!strcmp(cmd, "add")) {
		char *t_slot = strsep(&p, " \t");
		char *tok;
		unsigned int slot;
		struct l2sec_cls_rule r;

		if (!t_slot || kstrtouint(t_slot, 0, &slot) || slot < 1 || slot >= 32) {
			ret = -EINVAL;
			goto out;
		}
		memset(&r, 0, sizeof(r));
		r.active = true;
		r.action = 0;	/* default drop */

		while ((tok = strsep(&p, " \t")) != NULL) {
			char *eq = strchr(tok, '=');
			unsigned int v;

			if (!*tok || !eq)
				continue;
			*eq++ = '\0';
			if (!strcmp(tok, "mac_da") && mac_pton(eq, r.mac_da)) {
				r.has_mac_da = true;
			} else if (!strcmp(tok, "mac_sa") && mac_pton(eq, r.mac_sa)) {
				r.has_mac_sa = true;
			} else if (!strcmp(tok, "vid") && !kstrtouint(eq, 0, &v) && v <= 4095) {
				r.has_vid = true;
				r.vid = (u16)v;
			} else if (!strcmp(tok, "ethtype") && !kstrtouint(eq, 0, &v) && v <= 0xffff) {
				ret = l2_ethtype_encode_alloc(ni, (u16)v, &r.ethtype_enc);
				if (ret)
					goto out;
				r.has_ethtype = true;
				r.ethtype = (u16)v;
			} else if (!strcmp(tok, "spcl") && !kstrtouint(eq, 0, &v) && v < 32) {
				r.has_spcl = true;
				r.spcl_code = (u8)v;
			} else if (!strcmp(tok, "ip_sa") || !strcmp(tok, "ip_da")) {
				char *sl = strchr(eq, '/');
				u8 ip4[4];
				unsigned int plen = 32;

				if (sl) {
					*sl++ = '\0';
					if (kstrtouint(sl, 0, &plen) || plen > 32) {
						ret = -EINVAL;
						goto out;
					}
				}
				if (!in4_pton(eq, -1, ip4, -1, NULL)) {
					ret = -EINVAL;
					goto out;
				}
				if (!strcmp(tok, "ip_sa")) {
					r.has_ip_sa = true;
					r.ip_sa = get_unaligned_be32(ip4);
					r.ip_sa_plen = (u8)(plen == 32 ? 0 : plen);
				} else {
					r.has_ip_da = true;
					r.ip_da = get_unaligned_be32(ip4);
					r.ip_da_plen = (u8)(plen == 32 ? 0 : plen);
				}
			} else if (!strcmp(tok, "proto") && !kstrtouint(eq, 0, &v) && v <= 255) {
				r.has_proto = true;
				r.proto = (u8)v;
			} else if (!strcmp(tok, "dport") && !kstrtouint(eq, 0, &v) && v <= 65535) {
				r.has_dport = true;
				r.dport = (u16)v;
			} else if (!strcmp(tok, "sport") && !kstrtouint(eq, 0, &v) && v <= 65535) {
				r.has_sport = true;
				r.sport = (u16)v;
			} else if (!strcmp(tok, "action")) {
				if (!strcmp(eq, "drop"))
					r.action = 0;
				else if (!strcmp(eq, "trap"))
					r.action = 1;
				else if (!strcmp(eq, "permit"))
					r.action = 2;
				else {
					ret = -EINVAL;
					goto out;
				}
			} else if (!strcmp(tok, "cos") && !kstrtouint(eq, 0, &v) && v <= 7) {
				r.has_cos = true;
				r.cos = (u8)v;
			} else if (!strcmp(tok, "pol") && !kstrtouint(eq, 0, &v) && v < 512) {
				r.has_pol = true;
				r.pol_id = (u16)v;
			} else if (!strcmp(tok, "grp") && !kstrtouint(eq, 0, &v) && v < 8) {
				r.has_grp = true;
				r.grp_id = (u8)v;
			}
		}

		ret = l2_cls_program_slot(ni, slot, &r);
		if (!ret)
			l2sec.cls_rules[slot] = r;
	} else if (!strcmp(cmd, "del")) {
		char *t_slot = strsep(&p, " \t");
		unsigned int slot;
		struct l2sec_cls_rule empty = { 0 };

		if (!t_slot || kstrtouint(t_slot, 0, &slot) || slot < 1 || slot >= 32) {
			ret = -EINVAL;
			goto out;
		}
		ret = l2_cls_program_slot(ni, slot, &empty);
		if (!ret)
			l2sec.cls_rules[slot].active = false;
	} else if (!strcmp(cmd, "clear")) {
		unsigned int i;
		struct l2sec_cls_rule empty = { 0 };

		for (i = 1; i < 32; i++) {
			if (l2sec.cls_rules[i].active) {
				l2_cls_program_slot(ni, i, &empty);
				l2sec.cls_rules[i].active = false;
			}
		}
	} else {
		ret = -EINVAL;
	}

out:
	mutex_unlock(&l2sec.lock);
	return ret ? ret : (ssize_t)count;
}

static int l2_cls_open(struct inode *inode, struct file *file)
{
	return single_open(file, l2_cls_show, inode->i_private);
}

static const struct file_operations rtl_l2sec_cls_fops = {
	.owner = THIS_MODULE,
	.open = l2_cls_open,
	.read = seq_read,
	.write = l2_cls_write,
	.llseek = seq_lseek,
	.release = single_release,
};

/* ------------------------------------------------------------------------- */
/* debugfs: /sys/kernel/debug/rtl9617c_te/pfc (2.5G XGE6 802.1Qbb PFC)       */
/* ------------------------------------------------------------------------- */
static int pfc_show(struct seq_file *s, void *unused)
{
	struct rtl9617c_ni *ni = s->private;
	u32 reg;

	if (!ni->ports[RTL_NI_PORT_P6]) {
		seq_puts(s, "xge6_pfc: unsupported\n");
		return 0;
	}

	reg = rtl_ni_read(ni, NI_XGE6_FC_CFG);
	seq_printf(s, "xge6_pfc: qbb_tx=%u qbb_rx=%u pause_tx=%u pause_rx=%u raw=0x%08x\n",
		   !!(reg & NI_XGE6_FC_QBB_TX_EN),
		   !!(reg & NI_XGE6_FC_QBB_RX_EN),
		   !!(reg & NI_XGE6_FC_PAU_TX_EN),
		   !!(reg & NI_XGE6_FC_PAU_RX_EN),
		   reg);
	return 0;
}

static ssize_t pfc_write(struct file *file, const char __user *ubuf,
			 size_t count, loff_t *ppos)
{
	struct rtl9617c_ni *ni = file->f_inode->i_private;
	char buf[64];
	char *p, *tok;
	bool qbb_tx = false, qbb_rx = false;
	bool set_qbb = false;

	if (!ni->ports[RTL_NI_PORT_P6])
		return -EOPNOTSUPP;

	if (count == 0 || count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	strim(buf);
	p = buf;
	tok = strsep(&p, " \t");
	if (!tok)
		return -EINVAL;

	if (!strcmp(tok, "on") || !strcmp(tok, "1")) {
		qbb_tx = true;
		qbb_rx = true;
		set_qbb = true;
	} else if (!strcmp(tok, "off") || !strcmp(tok, "0")) {
		qbb_tx = false;
		qbb_rx = false;
		set_qbb = true;
	} else if (!strcmp(tok, "tx")) {
		qbb_tx = true;
		set_qbb = true;
	} else if (!strcmp(tok, "rx")) {
		qbb_rx = true;
		set_qbb = true;
	} else {
		return -EINVAL;
	}

	if (set_qbb) {
		u32 set = (qbb_tx ? NI_XGE6_FC_QBB_TX_EN : 0u) |
			  (qbb_rx ? NI_XGE6_FC_QBB_RX_EN : 0u);
		/* 802.1Qbb PFC is mutually exclusive with 802.3x Pause on XGE6 */
		u32 clr = NI_XGE6_FC_QBB_TX_EN | NI_XGE6_FC_QBB_RX_EN;

		if (set)
			clr |= NI_XGE6_FC_PAU_TX_EN | NI_XGE6_FC_PAU_RX_EN;
		rtl_ni_rmw(ni, NI_XGE6_FC_CFG, clr, set);
	}
	return (ssize_t)count;
}

static int pfc_open(struct inode *inode, struct file *file)
{
	return single_open(file, pfc_show, inode->i_private);
}

static const struct file_operations rtl_l2sec_pfc_fops = {
	.owner = THIS_MODULE,
	.open = pfc_open,
	.read = seq_read,
	.write = pfc_write,
	.llseek = seq_lseek,
	.release = single_release,
};

void rtl_ni_l2_sec_debugfs_init(struct rtl9617c_ni *ni, struct dentry *dir)
{
	if (!ni || IS_ERR_OR_NULL(dir))
		return;
	if (!l2sec.inited) {
		mutex_init(&l2sec.lock);
		l2sec.inited = true;
	}
	debugfs_create_file("storm", 0600, dir, ni, &rtl_l2sec_storm_fops);
	debugfs_create_file("specpkt", 0600, dir, ni, &rtl_l2sec_specpkt_fops);
	debugfs_create_file("l2_cls", 0600, dir, ni, &rtl_l2sec_cls_fops);
	debugfs_create_file("pfc", 0600, dir, ni, &rtl_l2sec_pfc_fops);
}
