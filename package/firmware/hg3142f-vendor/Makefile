# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

PKG_NAME:=hg3142f-vendor
PKG_VERSION:=4.19.235
PKG_RELEASE:=1
PKG_FLAGS:=nonshared
PKG_FILE_DEPENDS:=$(TOPDIR)/vendor

include $(INCLUDE_DIR)/package.mk

# Never strip or relink prebuilt modules.
RSTRIP:=:

define Package/hg3142f-vendor
  SECTION:=firmware
  CATEGORY:=Firmware
  TITLE:=FiberHome HG3142F Ethernet, PCIe and netfilter modules
  DEPENDS:=@TARGET_bcmbca
endef

define Build/Prepare
	cd $(TOPDIR)/vendor && sha256sum -c SHA256SUMS
	unsquashfs -d $(PKG_BUILD_DIR)/root $(TOPDIR)/vendor/rootfs-vendor.squashfs \
		lib/modules/$(PKG_VERSION)/extra lib/modules/$(PKG_VERSION)/netfilter
endef

define Build/Compile
endef

define Package/hg3142f-vendor/install
	$(INSTALL_DIR) $(1)/lib/modules/$(PKG_VERSION) $(1)/root/pon
	$(CP) $(PKG_BUILD_DIR)/root/lib/modules/$(PKG_VERSION)/extra \
		$(PKG_BUILD_DIR)/root/lib/modules/$(PKG_VERSION)/netfilter \
		$(1)/lib/modules/$(PKG_VERSION)/
	$(INSTALL_BIN) $(TOPDIR)/vendor/pon/pon50-up.sh $(1)/root/pon/
	$(INSTALL_DATA) $(TOPDIR)/vendor/pon/fhdrv_gpon_drv.ko $(1)/root/pon/
endef

$(eval $(call BuildPackage,hg3142f-vendor))
