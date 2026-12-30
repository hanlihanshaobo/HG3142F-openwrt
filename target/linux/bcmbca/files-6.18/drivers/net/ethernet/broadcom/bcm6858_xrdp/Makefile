# SPDX-License-Identifier: GPL-2.0-or-later
#
# Makefile for the Broadcom BCM68580 B0 XRDP / LPORT Ethernet driver.
#

ccflags-y += -Wall -Werror

obj-$(CONFIG_BCM6858_XRDP) += bcm6858_xrdp.o

bcm6858_xrdp-y := \
	bcm6858_pmc.o \
	bcm6858_mdio.o \
	bcm6858_lport.o \
	bcm6858_xrdp_main.o
