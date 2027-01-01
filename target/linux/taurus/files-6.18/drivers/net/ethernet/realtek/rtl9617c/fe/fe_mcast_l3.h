/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef RTL9617C_FE_MCAST_L3_H
#define RTL9617C_FE_MCAST_L3_H

struct rtl_fe;
struct rtl_fe_flow;
struct rtl_fe_mcast_l3;

struct rtl_fe_mcast_l3 *rtl_fe_mcast_l3_start(struct rtl_fe *fe);
void rtl_fe_mcast_l3_stop(struct rtl_fe_mcast_l3 *l3);
void rtl_fe_mcast_l3_invalidate(struct rtl_fe *fe, bool flush);
void rtl_fe_mcast_l3_flow_removed(struct rtl_fe *fe, struct rtl_fe_flow *flow);
void rtl_fe_mcast_l3_debugfs_init(struct rtl_fe *fe);

#endif /* RTL9617C_FE_MCAST_L3_H */
