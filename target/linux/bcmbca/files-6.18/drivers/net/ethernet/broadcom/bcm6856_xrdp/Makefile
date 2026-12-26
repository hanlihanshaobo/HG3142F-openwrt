# SPDX-License-Identifier: GPL-2.0-or-later
#
# Makefile for the Broadcom BCM685xx XRDP Ethernet driver.
#

ccflags-y += -Wall -Werror

obj-$(CONFIG_BCM6856_XRDP) += bcm6856_xrdp.o

bcm6856_xrdp-y := \
	bcm6856_xrdp_main.o \
	bcm6856_mdio5.o \
	bcm6856_sbpm.o \
	bcm6856_serdes.o \
	bcm6856_debug.o
