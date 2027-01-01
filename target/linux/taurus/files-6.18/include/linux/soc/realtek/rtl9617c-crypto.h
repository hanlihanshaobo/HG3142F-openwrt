/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef _LINUX_SOC_REALTEK_RTL9617C_CRYPTO_H
#define _LINUX_SOC_REALTEK_RTL9617C_CRYPTO_H

#include <linux/errno.h>
#include <linux/types.h>

/*
 * Exclusive handover interface for Realtek Taurus (RTL9617C) IPsec Crypto DMA
 * engine at 0x90500000.
 *
 * When acquired by the PE0/PE1 offload driver (mapped via PE ATU[7] to kseg1
 * 0xb5000000), ARM Linux crypto requests transparently fall back to ARMv8
 * AES-CE / software implementations while IRQ 57 is masked and PE owns the
 * hardware SRC/DST descriptor FIFOs exclusively in polled mode.
 */
#if IS_REACHABLE(CONFIG_CRYPTO_DEV_REALTEK_TAURUS)
int rtk_crypto_pe_acquire(u32 *rev_out, unsigned long *clk_hz_out);
void rtk_crypto_pe_release(void);
bool rtk_crypto_pe_is_owned(void);
#else
static inline int rtk_crypto_pe_acquire(u32 *rev_out, unsigned long *clk_hz_out)
{
	return -ENODEV;
}

static inline void rtk_crypto_pe_release(void)
{
}

static inline bool rtk_crypto_pe_is_owned(void)
{
	return false;
}
#endif

#endif /* _LINUX_SOC_REALTEK_RTL9617C_CRYPTO_H */
