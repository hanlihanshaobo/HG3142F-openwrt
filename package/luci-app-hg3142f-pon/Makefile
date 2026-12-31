#
# luci-app-hg3142f-pon — LuCI PON 管理页（HG3142F）
#
include $(TOPDIR)/rules.mk

PKG_NAME:=luci-app-hg3142f-pon
PKG_VERSION:=1.0
PKG_RELEASE:=4

include $(INCLUDE_DIR)/package.mk

define Package/luci-app-hg3142f-pon
  SECTION:=luci
  CATEGORY:=LuCI
  SUBMENU:=3. Applications
  TITLE:=PON management for HG3142F
  DEPENDS:=+luci-base +luci-mod-status +hg3142f-cfgstore +jshn +rpcd-mod-file +jsonfilter +ubus
  PKGARCH:=all
endef

define Package/luci-app-hg3142f-pon/description
  LuCI page for the HG3142F PON port: status, factory identity
  (auto-read from the cfgstore) and PON stack control.
endef

define Build/Compile
endef

define Package/luci-app-hg3142f-pon/install
	$(INSTALL_DIR) $(1)/www/luci-static/resources/view/network
	$(INSTALL_DATA) ./htdocs/luci-static/resources/view/network/pon.js \
		$(1)/www/luci-static/resources/view/network/pon.js
	$(INSTALL_DIR) $(1)/usr/share/luci/menu.d
	$(INSTALL_DATA) ./root/usr/share/luci/menu.d/luci-app-hg3142f-pon.json \
		$(1)/usr/share/luci/menu.d/luci-app-hg3142f-pon.json
	$(INSTALL_DIR) $(1)/usr/share/rpcd/acl.d
	$(INSTALL_DATA) ./root/usr/share/rpcd/acl.d/luci-app-hg3142f-pon.json \
		$(1)/usr/share/rpcd/acl.d/luci-app-hg3142f-pon.json
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) ./root/usr/sbin/hg3142f-pon-status $(1)/usr/sbin/hg3142f-pon-status
endef

$(eval $(call BuildPackage,luci-app-hg3142f-pon))
