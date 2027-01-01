// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * RTL9617C L3TE Hardware PIE (Proportional Integral controller Enhanced) AQM
 * & L3FE Hash AQM Flow-Size Classifier.
 *
 * Register layout & reset defaults verified from OEM ca-ne.ko
 * (aal_l3_te_pie_reset @0x75aa0) and fc_8277c.ko (rtk_fc_qos_aqm_set @0xbd570).
 *
 * Hardware mutual-exclusion invariant:
 *   L3TE_TE_GLB_CTRL[24] (cm_selection) switches globally between WRED (0)
 *   and PIE (1), sharing L3TE_PIE_WRED_PORT_EN(0..3) at NE+0x9080..0x908c.
 *   Enabling PIE automatically clears WRED_EN and sets cm_selection=1 +
 *   HS_AQM_SET.aqm_enable=1, action_type=0; disabling restores cm_selection=0.
 */

#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/kstrtox.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include "ni_te_flow.h"
#include "ni_pie.h"

static inline u32 pie_read(struct rtl_te_flow *te, u32 reg)
{
	u32 val = 0;

	regmap_read(te->regs, reg, &val);
	return val;
}

static inline void pie_write(struct rtl_te_flow *te, u32 reg, u32 val)
{
	regmap_write(te->regs, reg, val);
}

/* Cap indirect VOQ map poll under IRQ-off spinlock to 200 us per entry. */
#define PIE_VOQ_MAP_POLL_MAX		200u

static int pie_voq_map_wait(struct rtl_te_flow *te)
{
	unsigned int i;

	for (i = 0; i < PIE_VOQ_MAP_POLL_MAX; i++) {
		if (!(pie_read(te, L3TE_PIE_VOQ_MAP_ACC) & L3TE_IND_BUSY))
			return 0;
		udelay(1);
	}
	return -ETIMEDOUT;
}

static int pie_voq_map_write_locked(struct rtl_te_flow *te, u8 lpid, u8 cos,
				    u8 pie_voq, bool ena)
{
	u32 addr = (((u32)lpid & 0x1fU) << 3) | (cos & 0x7U);
	u32 data = (pie_voq & 0xfU) | (ena ? BIT(4) : 0U);

	pie_write(te, L3TE_PIE_VOQ_MAP_DATA, data);
	pie_write(te, L3TE_PIE_VOQ_MAP_ACC,
		  L3TE_IND_BUSY | L3TE_IND_WRITE | addr);
	return pie_voq_map_wait(te);
}

static int pie_voq_map_read_locked(struct rtl_te_flow *te, u8 lpid, u8 cos,
				   u8 *pie_voq, bool *ena)
{
	u32 addr = (((u32)lpid & 0x1fU) << 3) | (cos & 0x7U);
	u32 data;
	int ret;

	pie_write(te, L3TE_PIE_VOQ_MAP_ACC, L3TE_IND_BUSY | addr);
	ret = pie_voq_map_wait(te);
	if (ret)
		return ret;
	data = pie_read(te, L3TE_PIE_VOQ_MAP_DATA);
	*pie_voq = data & 0xfU;
	*ena = !!(data & BIT(4));
	return 0;
}

/* Reproduces OEM aal_l3_te_pie_reset (@0x75aa0) silicon defaults. */
static int pie_hw_reset(struct rtl_te_flow *te)
{
	unsigned long flags;
	unsigned int p, v, lpid, cos, w;
	int ret = 0;

	spin_lock_irqsave(&te->lock, flags);
	for (p = 0; p < L3TE_PIE_POOLS; p++) {
		pie_write(te, L3TE_PIE_BUFF_THRESH(p), 0xaaaaU);
		pie_write(te, L3TE_PIE_AB_VAL(p), 2U | (17U << 6));
		pie_write(te, L3TE_PIE_DP_CEIL(p), 0x20000U);
		pie_write(te, L3TE_PIE_DP_HIGH(p), 0x01000000U);
		pie_write(te, L3TE_PIE_DP_LOW(p), 0x4000U);
		pie_write(te, L3TE_PIE_DP_BURST(p), 100U);
		pie_write(te, L3TE_PIE_MEAN_PKT(p), 7U);
		pie_write(te, L3TE_PIE_QFULL_THRESH(p), 0x1e000U);
		pie_write(te, L3TE_PIE_TIMER_BURST_DEC(p), 10U);
		/* Zero banked PIE runtime state words for pool p */
		pie_write(te, L3TE_PIE_STATUS_SEL, p);
		for (w = 0; w < L3TE_PIE_STATE_WORDS; w++)
			pie_write(te, L3TE_PIE_QSTATE + w * 4U, 0);
	}
	pie_write(te, L3TE_PIE_STATUS_SEL, 0);

	for (v = 0; v < L3TE_PIE_VOQS; v++) {
		for (p = 0; p < L3TE_PIE_POOLS; p++) {
			pie_write(te, L3TE_PIE_BURST_RESET(v, p), 1000000U);
			pie_write(te, L3TE_PIE_LAT_HI(v, p), 200000U);
			pie_write(te, L3TE_PIE_LAT_LO(v, p), 5000U);
			pie_write(te, L3TE_PIE_LAT_TARGET(v, p), 1000U);
		}
		/* Default 1 Gbps = 125,000,000 Bps (0x07735940) */
		pie_write(te, L3TE_PIE_MAX_SVC_RATE(v), 0x07735940U);
		pie_write(te, L3TE_PIE_PEAK_RATE(v), 0x07735940U);
	}

	pie_write(te, L3TE_PIE_DP_RAND_CFG, 0);
	pie_write(te, L3TE_PIE_DP_THRESH, 0x800U);
	pie_write(te, L3TE_PIE_TBC_MODE, 0);
	pie_write(te, L3TE_PIE_TIMER_SCALAR, 1U);
	pie_write(te, L3TE_PIE_TIMER_INTERVAL, 150U);

	/* Hash AQM classifier defaults (Small/Mid/Big thresholds) */
	pie_write(te, L3FE_HS_AQM_MID, L3FE_HS_AQM_MID_DEFAULT);
	pie_write(te, L3FE_HS_AQM_BIG, L3FE_HS_AQM_BIG_DEFAULT);
	pie_write(te, L3FE_HS_AQM_INTER, L3FE_HS_AQM_INTER_DEFAULT);
	spin_unlock_irqrestore(&te->lock, flags);

	for (lpid = 0; lpid < 32U && !ret; lpid++) {
		for (cos = 0; cos < 8U && !ret; cos++) {
			spin_lock_irqsave(&te->lock, flags);
			ret = pie_voq_map_write_locked(te, lpid, cos, 0, false);
			spin_unlock_irqrestore(&te->lock, flags);
		}
		cond_resched();
	}
	return ret;
}

struct pie_show_snap {
	u32 glb;
	u32 aqm_set;
	u32 aqm_mid;
	u32 aqm_big;
	u32 aqm_inter;
	u32 port_en[4];
	u32 buff[L3TE_PIE_POOLS];
	u32 ab[L3TE_PIE_POOLS];
	u32 ceil[L3TE_PIE_POOLS];
	u32 burst[L3TE_PIE_POOLS];
	u32 mean[L3TE_PIE_POOLS];
	u32 qfull[L3TE_PIE_POOLS];
	u32 qstate[L3TE_PIE_POOLS];
	u32 qdelay[L3TE_PIE_VOQS];
	u32 accu[L3TE_PIE_VOQS];
	u32 target[L3TE_PIE_VOQS];
	u32 svc_rate[L3TE_PIE_VOQS];
	u32 peak[L3TE_PIE_VOQS];
};

static int pie_show(struct seq_file *s, void *unused)
{
	struct rtl_te_flow *te = s->private;
	struct pie_show_snap *snap;
	unsigned long flags;
	unsigned int i, p, v;

	snap = kzalloc(sizeof(*snap), GFP_KERNEL);
	if (!snap)
		return -ENOMEM;

	spin_lock_irqsave(&te->lock, flags);
	snap->glb = pie_read(te, L3TE_TE_GLB_CTRL);
	snap->aqm_set = pie_read(te, L3FE_HS_AQM_SET);
	snap->aqm_mid = pie_read(te, L3FE_HS_AQM_MID);
	snap->aqm_big = pie_read(te, L3FE_HS_AQM_BIG);
	snap->aqm_inter = pie_read(te, L3FE_HS_AQM_INTER);
	for (i = 0; i < 4; i++)
		snap->port_en[i] = pie_read(te, L3TE_PIE_WRED_PORT_EN(i));

	for (p = 0; p < L3TE_PIE_POOLS; p++) {
		snap->buff[p] = pie_read(te, L3TE_PIE_BUFF_THRESH(p)) & 0x1fffffU;
		snap->ab[p] = pie_read(te, L3TE_PIE_AB_VAL(p));
		snap->ceil[p] = pie_read(te, L3TE_PIE_DP_CEIL(p)) & 0x0fffffffU;
		snap->burst[p] = pie_read(te, L3TE_PIE_DP_BURST(p)) & 0x1fffffU;
		snap->mean[p] = pie_read(te, L3TE_PIE_MEAN_PKT(p)) & 0xfU;
		snap->qfull[p] = pie_read(te, L3TE_PIE_QFULL_THRESH(p)) & 0x1fffffU;
		pie_write(te, L3TE_PIE_STATUS_SEL, p);
		snap->qstate[p] = pie_read(te, L3TE_PIE_QSTATE);
	}

	for (v = 0; v < L3TE_PIE_VOQS; v++) {
		snap->target[v] = pie_read(te, L3TE_PIE_LAT_TARGET(v, 0)) & 0x1fffffU;
		snap->svc_rate[v] = pie_read(te, L3TE_PIE_MAX_SVC_RATE(v));
		snap->peak[v] = pie_read(te, L3TE_PIE_PEAK_RATE(v));
		pie_write(te, L3TE_PIE_STATUS_SEL, (v << 4) | (v << 12));
		snap->qdelay[v] = pie_read(te, L3TE_PIE_CURR_QDELAY) & 0x1fffffU;
		snap->accu[v] = pie_read(te, L3TE_PIE_CURR_ACCU_BYTES) & 0x1fffffU;
	}
	pie_write(te, L3TE_PIE_STATUS_SEL, 0);
	spin_unlock_irqrestore(&te->lock, flags);

	seq_printf(s,
		   "mode=%s cm_selection=%u wred_en=%u ecn=%u aqm_set=0x%08x aqm_mid=0x%08x aqm_big=0x%08x aqm_inter=0x%08x\n",
		   (snap->glb & L3TE_GLB_CTRL_CM_SEL_PIE) ? "pie" : "wred",
		   !!(snap->glb & L3TE_GLB_CTRL_CM_SEL_PIE),
		   !!(snap->glb & L3TE_GLB_CTRL_WRED_EN),
		   !!(snap->glb & L3TE_GLB_CTRL_MARK_ECN_EN),
		   snap->aqm_set, snap->aqm_mid, snap->aqm_big, snap->aqm_inter);
	seq_printf(s, "port_en=%08x %08x %08x %08x\n",
		   snap->port_en[0], snap->port_en[1],
		   snap->port_en[2], snap->port_en[3]);

	for (p = 0; p < L3TE_PIE_POOLS; p++)
		seq_printf(s,
			   "pool[%u] buff=%u a=%u b=%u dp_ceil=0x%x burst_us=%u mean_log2=%u qfull=%u qstate=0x%08x\n",
			   p, snap->buff[p], snap->ab[p] & 0x3fU,
			   (snap->ab[p] >> 6) & 0x3ffU,
			   snap->ceil[p], snap->burst[p], snap->mean[p],
			   snap->qfull[p], snap->qstate[p]);

	for (v = 0; v < L3TE_PIE_VOQS; v++) {
		u32 st0 = (snap->qstate[0] >> (v * 2)) & 0x3U;
		const char *sname = st0 == 1 ? "ACTIVE" :
				    st0 >= 2 ? "QUIESCENT" : "INACTIVE";

		seq_printf(s,
			   "voq[%2u] state=%s target_us=%u svc_bps=%u peak_bps=%u qdelay_us=%u accu_bytes=%u\n",
			   v, sname, snap->target[v], snap->svc_rate[v],
			   snap->peak[v], snap->qdelay[v], snap->accu[v]);
	}

	kfree(snap);

	for (i = 0; i < 32 * 8; i++) {
		u8 mapped_voq = 0;
		bool mapped_en = false;
		int ret;

		spin_lock_irqsave(&te->lock, flags);
		ret = pie_voq_map_read_locked(te, i >> 3, i & 7,
					      &mapped_voq, &mapped_en);
		spin_unlock_irqrestore(&te->lock, flags);
		if (ret)
			break;
		if (mapped_en)
			seq_printf(s, "map lpid=%u cos=%u pie_voq=%u\n",
				   i >> 3, i & 7, mapped_voq);
		if ((i & 7) == 7)
			cond_resched();
	}
	return 0;
}

static ssize_t pie_debugfs_write(struct file *file, const char __user *ubuf,
				 size_t count, loff_t *ppos)
{
	struct seq_file *seq = file->private_data;
	struct rtl_te_flow *te = seq->private;
	char buf[192], *cur, *cmd, *tok[8];
	unsigned int ntok = 0;
	unsigned long flags;
	int ret = 0;

	if (!count || count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';

	cur = buf;
	cmd = strsep(&cur, " \t\r\n");
	if (!cmd || !*cmd)
		return -EINVAL;
	while (ntok < ARRAY_SIZE(tok)) {
		char *t = strsep(&cur, " \t\r\n");

		if (!t)
			break;
		if (!*t)
			continue;
		tok[ntok++] = t;
	}

	if (!strcmp(cmd, "reset")) {
		ret = pie_hw_reset(te);
	} else if (!strcmp(cmd, "enable")) {
		u32 en, glb, aqm;

		if (ntok != 1 || kstrtou32(tok[0], 0, &en) || en > 1)
			return -EINVAL;
		spin_lock_irqsave(&te->lock, flags);
		glb = pie_read(te, L3TE_TE_GLB_CTRL);
		aqm = pie_read(te, L3FE_HS_AQM_SET);
		if (en) {
			/* Mutual exclusion: PIE sets cm_selection=1 and clears WRED_EN */
			glb &= ~L3TE_GLB_CTRL_WRED_EN;
			glb |= L3TE_GLB_CTRL_CM_SEL_PIE;
			aqm |= L3FE_HS_AQM_SET_EN;
			aqm &= ~L3FE_HS_AQM_SET_ACT_WRED;
		} else {
			glb &= ~L3TE_GLB_CTRL_CM_SEL_PIE;
			aqm &= ~L3FE_HS_AQM_SET_EN;
		}
		pie_write(te, L3FE_HS_AQM_SET, aqm);
		pie_write(te, L3TE_TE_GLB_CTRL, glb);
		spin_unlock_irqrestore(&te->lock, flags);
	} else if (!strcmp(cmd, "port")) {
		u32 dir, ldpid, en, idx, w, reg, val;

		if (ntok != 3 || kstrtou32(tok[0], 0, &dir) ||
		    kstrtou32(tok[1], 0, &ldpid) ||
		    kstrtou32(tok[2], 0, &en) ||
		    dir > 1 || ldpid > 63 || en > 1)
			return -EINVAL;
		idx = (dir << 6) | ldpid;
		w = idx >> 5;
		reg = L3TE_PIE_WRED_PORT_EN(w);
		spin_lock_irqsave(&te->lock, flags);
		val = pie_read(te, reg);
		if (en)
			val |= BIT(idx & 31);
		else
			val &= ~BIT(idx & 31);
		pie_write(te, reg, val);
		spin_unlock_irqrestore(&te->lock, flags);
	} else if (!strcmp(cmd, "map")) {
		u32 lpid, cos, pvoq, en;

		if (ntok != 4 || kstrtou32(tok[0], 0, &lpid) ||
		    kstrtou32(tok[1], 0, &cos) ||
		    kstrtou32(tok[2], 0, &pvoq) ||
		    kstrtou32(tok[3], 0, &en) ||
		    lpid > 31 || cos > 7 || pvoq >= L3TE_PIE_VOQS || en > 1)
			return -EINVAL;
		spin_lock_irqsave(&te->lock, flags);
		ret = pie_voq_map_write_locked(te, lpid, cos, pvoq, !!en);
		spin_unlock_irqrestore(&te->lock, flags);
	} else if (!strcmp(cmd, "target")) {
		u32 v_start = 0, v_end = L3TE_PIE_VOQS;
		u32 p_start = 0, p_end = L3TE_PIE_POOLS;
		u32 tgt, lo = 0, hi = 0, brst = 0;
		bool set_lo = false, set_hi = false, set_brst = false;
		unsigned int v, p;

		if (ntok < 3 || ntok > 6)
			return -EINVAL;
		if (strcmp(tok[0], "all")) {
			if (kstrtou32(tok[0], 0, &v_start) ||
			    v_start >= L3TE_PIE_VOQS)
				return -EINVAL;
			v_end = v_start + 1;
		}
		if (strcmp(tok[1], "all")) {
			if (kstrtou32(tok[1], 0, &p_start) ||
			    p_start >= L3TE_PIE_POOLS)
				return -EINVAL;
			p_end = p_start + 1;
		}
		if (kstrtou32(tok[2], 0, &tgt) || tgt > 0x1fffffU)
			return -EINVAL;
		if (ntok >= 4) {
			if (kstrtou32(tok[3], 0, &lo) || lo > 0x1fffffU)
				return -EINVAL;
			set_lo = true;
		}
		if (ntok >= 5) {
			if (kstrtou32(tok[4], 0, &hi) || hi > 0x1fffffU)
				return -EINVAL;
			set_hi = true;
		}
		if (ntok >= 6) {
			if (kstrtou32(tok[5], 0, &brst) || brst > 0x1fffffU)
				return -EINVAL;
			set_brst = true;
		}
		spin_lock_irqsave(&te->lock, flags);
		for (v = v_start; v < v_end; v++) {
			for (p = p_start; p < p_end; p++) {
				pie_write(te, L3TE_PIE_LAT_TARGET(v, p), tgt);
				if (set_lo)
					pie_write(te, L3TE_PIE_LAT_LO(v, p), lo);
				if (set_hi)
					pie_write(te, L3TE_PIE_LAT_HI(v, p), hi);
				if (set_brst)
					pie_write(te, L3TE_PIE_BURST_RESET(v, p),
						  brst);
			}
		}
		spin_unlock_irqrestore(&te->lock, flags);
	} else if (!strcmp(cmd, "rate")) {
		u32 v_start = 0, v_end = L3TE_PIE_VOQS;
		u32 svc_mbps, peak_mbps;
		u64 svc_bps, peak_bps;
		unsigned int v;

		if (ntok < 2 || ntok > 3)
			return -EINVAL;
		if (strcmp(tok[0], "all")) {
			if (kstrtou32(tok[0], 0, &v_start) ||
			    v_start >= L3TE_PIE_VOQS)
				return -EINVAL;
			v_end = v_start + 1;
		}
		if (kstrtou32(tok[1], 0, &svc_mbps) || !svc_mbps ||
		    svc_mbps > 10000)
			return -EINVAL;
		peak_mbps = svc_mbps;
		if (ntok == 3 && (kstrtou32(tok[2], 0, &peak_mbps) ||
				  !peak_mbps || peak_mbps > 10000))
			return -EINVAL;
		svc_bps = (u64)svc_mbps * 125000ULL;
		peak_bps = (u64)peak_mbps * 125000ULL;
		spin_lock_irqsave(&te->lock, flags);
		for (v = v_start; v < v_end; v++) {
			pie_write(te, L3TE_PIE_MAX_SVC_RATE(v), (u32)svc_bps);
			pie_write(te, L3TE_PIE_PEAK_RATE(v), (u32)peak_bps);
		}
		spin_unlock_irqrestore(&te->lock, flags);
	} else if (!strcmp(cmd, "pool")) {
		u32 p, buff, a, b, ceil, qfull, burst, mean;

		if (ntok != 8 || kstrtou32(tok[0], 0, &p) ||
		    kstrtou32(tok[1], 0, &buff) || kstrtou32(tok[2], 0, &a) ||
		    kstrtou32(tok[3], 0, &b) || kstrtou32(tok[4], 0, &ceil) ||
		    kstrtou32(tok[5], 0, &qfull) ||
		    kstrtou32(tok[6], 0, &burst) ||
		    kstrtou32(tok[7], 0, &mean) ||
		    p >= L3TE_PIE_POOLS || buff > 0x1fffffU || a > 0x3fU ||
		    b > 0x3ffU || ceil > 0x0fffffffU || qfull > 0x1fffffU ||
		    burst > 0x1fffffU || mean > 15)
			return -EINVAL;
		spin_lock_irqsave(&te->lock, flags);
		pie_write(te, L3TE_PIE_BUFF_THRESH(p), buff);
		pie_write(te, L3TE_PIE_AB_VAL(p), a | (b << 6));
		pie_write(te, L3TE_PIE_DP_CEIL(p), ceil);
		pie_write(te, L3TE_PIE_QFULL_THRESH(p), qfull);
		pie_write(te, L3TE_PIE_DP_BURST(p), burst);
		pie_write(te, L3TE_PIE_MEAN_PKT(p), mean);
		spin_unlock_irqrestore(&te->lock, flags);
	} else if (!strcmp(cmd, "aqm")) {
		u32 mid, big, inter = L3FE_HS_AQM_INTER_DEFAULT;

		if (ntok < 2 || ntok > 3 || kstrtou32(tok[0], 0, &mid) ||
		    kstrtou32(tok[1], 0, &big))
			return -EINVAL;
		if (ntok == 3 && kstrtou32(tok[2], 0, &inter))
			return -EINVAL;
		spin_lock_irqsave(&te->lock, flags);
		pie_write(te, L3FE_HS_AQM_MID, mid);
		pie_write(te, L3FE_HS_AQM_BIG, big);
		pie_write(te, L3FE_HS_AQM_INTER, inter);
		spin_unlock_irqrestore(&te->lock, flags);
	} else if (!strcmp(cmd, "ecn")) {
		u32 en, glb, arb;

		if (ntok != 1 || kstrtou32(tok[0], 0, &en) || en > 1)
			return -EINVAL;
		spin_lock_irqsave(&te->lock, flags);
		glb = pie_read(te, L3TE_TE_GLB_CTRL);
		arb = pie_read(te, L3TE_L2FE_ARB_CTRL);
		if (en) {
			glb |= L3TE_GLB_CTRL_MARK_ECN_EN |
			       L3TE_GLB_CTRL_WRED_ECN_EN;
			arb |= L3TE_L2FE_ARB_CTRL_IP_ECN_EN;
		} else {
			glb &= ~(L3TE_GLB_CTRL_MARK_ECN_EN |
				 L3TE_GLB_CTRL_WRED_ECN_EN);
		}
		pie_write(te, L3TE_TE_GLB_CTRL, glb);
		pie_write(te, L3TE_L2FE_ARB_CTRL, arb);
		spin_unlock_irqrestore(&te->lock, flags);
	} else {
		return -EINVAL;
	}

	return ret ? ret : (ssize_t)count;
}

static int pie_open(struct inode *inode, struct file *file)
{
	return single_open(file, pie_show, inode->i_private);
}

static const struct file_operations rtl_te_pie_fops = {
	.owner = THIS_MODULE,
	.open = pie_open,
	.read = seq_read,
	.write = pie_debugfs_write,
	.llseek = seq_lseek,
	.release = single_release,
};

void rtl_te_pie_debugfs_init(struct rtl_te_flow *te, struct dentry *dir)
{
	if (!te || !dir)
		return;
	debugfs_create_file("pie", 0600, dir, te, &rtl_te_pie_fops);
}
