# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

ARCH:=aarch64
BOARD:=taurus
BOARDNAME:=Realtek Taurus
SUBTARGETS:=generic
FEATURES:=audio fpu nand ramdisk squashfs
CPU_TYPE:=cortex-a53

KERNEL_PATCHVER:=6.18

include $(INCLUDE_DIR)/target.mk
DEFAULT_PACKAGES += ubi-utils nand-utils ucode-mod-uci kmod-gpio-button-hotplug fitblk

define Target/Description
  Native OpenWrt support for Realtek Taurus (RTL9617C / RTL9615C / RTL9607DM) SoC family routers
endef

$(eval $(call BuildTarget))
