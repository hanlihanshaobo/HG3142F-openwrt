# SPDX-License-Identifier: GPL-2.0-or-later
include $(TOPDIR)/rules.mk

ARCH:=aarch64
BOARD:=bcmbca
BOARDNAME:=Broadcom BCMBCA
SUBTARGETS:=generic armv7
SCAN_DEPS = dts dts/*.dts */target.mk
FEATURES:=fpu ramdisk gpio

KERNEL_PATCHVER:=6.18

include $(INCLUDE_DIR)/target.mk
DEFAULT_PACKAGES += ucode-mod-uci kmod-gpio-button-hotplug

define Target/Description
  Build ImmortalWrt for BCM6855 (ARMv7) and BCM6856/6858 (ARM64) gateways.
endef

$(eval $(call BuildTarget))
