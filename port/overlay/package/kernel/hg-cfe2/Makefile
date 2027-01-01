# SPDX-License-Identifier: GPL-2.0-or-later
include $(TOPDIR)/rules.mk

PKG_NAME:=hg-cfe2
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-or-later

include $(INCLUDE_DIR)/kernel.mk
include $(INCLUDE_DIR)/package.mk

define KernelPackage/hg-cfe2
  SUBMENU:=Network Devices
  TITLE:=HG3142F BCM6855 CFE2 single-port Ethernet experiment
  DEPENDS:=@TARGET_bcmbca
  FILES:=$(PKG_BUILD_DIR)/hg_cfe2_net.ko $(PKG_BUILD_DIR)/hg_cfe2_probe.ko
endef

define KernelPackage/hg-cfe2/install
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/cfe2.init $(1)/etc/init.d/cfe2
endef

define Build/Prepare
	$(INSTALL_DIR) $(PKG_BUILD_DIR)
	$(CP) ./src/. $(PKG_BUILD_DIR)/
endef

define Build/Compile
	+$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" modules
endef

$(eval $(call KernelPackage,hg-cfe2))
