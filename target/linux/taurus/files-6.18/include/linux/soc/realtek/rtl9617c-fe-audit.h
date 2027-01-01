/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef _LINUX_SOC_REALTEK_RTL9617C_FE_AUDIT_H
#define _LINUX_SOC_REALTEK_RTL9617C_FE_AUDIT_H

#include <linux/in.h>
#include <linux/in6.h>
#include <linux/types.h>

/*
 * Optional RCU callback hook exported by rtl9617c L3FE so out-of-tree
 * classifiers (such as rtl9617c-dpi) can assign an L3TE POL2 bidirectional
 * hardware audit group (1..31) at flow-offload install time without introducing
 * a hard module dependency.
 *
 * Group 0 means "unassigned / skip".  Groups 1..31 map onto the 64-slot L3TE
 * POL2 table as:
 *   - Uplink   (LAN -> WAN): POL2 slot = grp      (1..31)
 *   - Downlink (WAN -> LAN): POL2 slot = 32 + grp (33..63)
 */
#define RTL_FE_AUDIT_MAX_GROUPS		32U
#define RTL_FE_AUDIT_GRP_OTHER		31U

struct rtl_fe_audit_tuple {
	u8 family;		/* AF_INET or AF_INET6 */
	u8 proto;		/* IPPROTO_TCP or IPPROTO_UDP */
	u8 cos;			/* 0..7 */
	bool uplink;		/* true = LAN -> WAN, false = WAN -> LAN */
	__be16 sport;		/* canonical original LAN source port */
	__be16 dport;		/* canonical original remote dest port */
	union {
		struct {
			__be32 src;
			__be32 dst;
		} v4;
		struct {
			struct in6_addr src;
			struct in6_addr dst;
		} v6;
	} ip;
};

typedef int (*rtl_fe_audit_lookup_fn)(const struct rtl_fe_audit_tuple *tuple);

#if IS_ENABLED(CONFIG_RTL9617C_FE)
int rtl_fe_register_audit_hook(rtl_fe_audit_lookup_fn fn);
void rtl_fe_unregister_audit_hook(rtl_fe_audit_lookup_fn fn);
#else
static inline int rtl_fe_register_audit_hook(rtl_fe_audit_lookup_fn fn)
{
	return -EOPNOTSUPP;
}
static inline void rtl_fe_unregister_audit_hook(rtl_fe_audit_lookup_fn fn)
{
}
#endif

#endif /* _LINUX_SOC_REALTEK_RTL9617C_FE_AUDIT_H */
