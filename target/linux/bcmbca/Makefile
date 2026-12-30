# SPDX-License-Identifier: GPL-2.0-or-later
include $(TOPDIR)/rules.mk

ARCH:=aarch64
BOARD:=bcmbca
BOARDNAME:=Broadcom BCMBCA (ARM64)
SUBTARGETS:=generic
FEATURES:=fpu nand ramdisk squashfs usb gpio
CPU_TYPE:=cortex-a53

KERNEL_PATCHVER:=6.18

include $(INCLUDE_DIR)/target.mk
DEFAULT_PACKAGES += ubi-utils nand-utils ucode-mod-uci kmod-gpio-button-hotplug fitblk

define Target/Description
  Pure-source ImmortalWrt support for Broadcom BCMBCA ARM64 (BCM68560_B1: TEWA-1108V / FiberHome HG5382A3; BCM68580_B0: Sony NSD-G3000T) routers
endef

$(eval $(call BuildTarget))
