# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

ARCH:=arm
BOARD:=bcmbca
BOARDNAME:=Broadcom BCMBCA (ARMv7)
SUBTARGETS:=generic
FEATURES:=nand squashfs gpio
CPU_TYPE:=cortex-a7
KERNEL_PATCHVER:=4.19
DEVICE_TYPE:=basic

include $(INCLUDE_DIR)/target.mk

DEFAULT_PACKAGES += dnsmasq firewall iptables ip6tables odhcp6c odhcpd-ipv6only \
	ubi-utils nand-utils

define Target/Description
  Broadcom BCM6855x with the FiberHome Linux 4.19.235 FIT and matching drivers.
endef

# Keep OpenWrt target discovery, package and image rules. Only the target
# kernel build is replaced: no kernel source or module ABI is available.
ifeq ($(TARGET_BUILD)$(DUMP),1)
  include ./vendor.mk
endif

$(eval $(call BuildTarget))
