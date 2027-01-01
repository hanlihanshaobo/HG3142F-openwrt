/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef BCM6855_CFE2_H
#define BCM6855_CFE2_H

#include <linux/of_address.h>

#define CFE2_BASE 0x82000000
#define CFE2_SIZE 0x008ac000
#define CFE2_SRAM 0x00700000
#define CFE2_RNR  0x00800000
#define CFE2_CRC  0x350fd58d

/* Only the BCM6855 GEN45 layout is supported. The ARM64 drivers own their
 * own, incompatible register maps and Runner protocols.
 */
static inline bool bcm6855_cfe2_present(void)
{
	struct device_node *np;
	struct resource res;
	bool found;

	if (!of_machine_is_compatible("brcm,bcm6855"))
		return false;
	np = of_find_compatible_node(NULL, NULL, "brcm,bcm6855-cfe2");
	if (!np)
		return false;
	found = of_device_is_available(np) && !of_address_to_resource(np, 0, &res) &&
		res.start == CFE2_BASE && resource_size(&res) == CFE2_SIZE;
	of_node_put(np);
	return found;
}
#endif
