#
# hg3142f-cfgstore — FiberHome factory(cfgstore) 出厂身份读取
#
include $(TOPDIR)/rules.mk

PKG_NAME:=hg3142f-cfgstore
PKG_VERSION:=1.0
PKG_RELEASE:=1

PKG_BUILD_DIR:=$(BUILD_DIR)/$(PKG_NAME)-$(PKG_VERSION)

include $(INCLUDE_DIR)/package.mk

define Package/hg3142f-cfgstore
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=FiberHome cfgstore factory identity reader (HG3142F)
  DEPENDS:=
endef

define Package/hg3142f-cfgstore/description
  Reads the FiberHome cfgstore in the factory MTD partition and prints
  device SN, base MAC, GPON SN/password and other factory identity fields.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) -o $(PKG_BUILD_DIR)/hg3142f-cfgstore \
		$(PKG_BUILD_DIR)/hg3142f-cfgstore.c $(PKG_BUILD_DIR)/puff.c
endef

define Package/hg3142f-cfgstore/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/hg3142f-cfgstore $(1)/usr/sbin/hg3142f-cfgstore
endef

$(eval $(call BuildPackage,hg3142f-cfgstore))
