/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef RTL9617C_FE_CLS_H
#define RTL9617C_FE_CLS_H

#include <linux/types.h>

struct rtl_fe;

/*
 * Partition the 256-entry L3FE CLS TCAM cleanly between tunnel decap
 * (rows 0..15 in profile 0, 128..143 in profile 1), generic ACL / PBR /
 * CIDR longest-prefix rules (rows 16..127 in profile 0, 144..241 in profile 1),
 * and per-port ingress POL3 catch-all pairs (rows 242..255 in profile 1,
 * rslt_type=2 so L3FE-miss / CPU-trapped frames are policed without shadowing
 * default FIB rslt_type=0, user CLS rslt_type=1, or tunnel decap rslt_type=3).
 * Default FIBs 1024..1039 are never touched here.
 */
#define RTL_FE_CLS_USER_BASE		16U
#define RTL_FE_CLS_USER_ROWS		(RTL_FE_CLS_KEY_PROFILE_ENTRIES - \
					 RTL_FE_CLS_USER_BASE)
#define RTL_FE_CLS_PORT_POL3_SLOTS	7U	/* Ethernet ports 0..6 (2 rows each) */
#define RTL_FE_CLS_LAN_USER_ROWS	(RTL_FE_CLS_USER_ROWS - \
					 2U * RTL_FE_CLS_PORT_POL3_SLOTS)
#define RTL_FE_CLS_PROFILES		2U

int rtl_fe_cls_init(struct rtl_fe *fe);
void rtl_fe_cls_exit(struct rtl_fe *fe);
void rtl_fe_cls_debugfs_init(struct rtl_fe *fe);
int rtl_fe_cls_port_pol3_sync_locked(struct rtl_fe *fe);
void rtl_fe_cls_port_pol3_clear_locked(struct rtl_fe *fe);

#endif /* RTL9617C_FE_CLS_H */
