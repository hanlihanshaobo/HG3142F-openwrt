# SPDX-License-Identifier: GPL-2.0-or-later

include $(TOPDIR)/rules.mk

PKG_NAME:=g3000t-tools
PKG_VERSION:=1.0
PKG_RELEASE:=2
PKG_LICENSE:=GPL-2.0-or-later

include $(INCLUDE_DIR)/package.mk

define Package/g3000t-tools
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=Sony NSD-G3000T zero-blob CLM/PHY FW helpers & Z-Wave SerialAPI probe
  DEPENDS:=@TARGET_bcmbca
endef

define Package/g3000t-tools/description
  Lightweight, zero-dependency C utilities for the Sony NSD-G3000T (BCM68580):
  - g3000t-gen-clm: generates a multi-country BCM43684B0 CLM v27.1 BLOB
    locally from the device's extracted stock rtecdc.bin (zero blobs bundled).
  - g3000t-extract-phy-fw: extracts bcm84891l_b0.bin (10G PHY) and
    bcm6858_merlin.bin (10G SerDes) locally from read-only stock kfs_2
    filestruct_full.bin (zero blobs bundled).
  - g3000t-zwave-probe: queries the on-board Silicon Labs ZGM130S Z-Wave 700
    SoC over /dev/ttyHS0 via standard read-only SerialAPI commands.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c99 -Wall -Wextra -Werror \
		$(PKG_BUILD_DIR)/g3000t-gen-clm.c -o $(PKG_BUILD_DIR)/g3000t-gen-clm
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c99 -Wall -Wextra -Werror \
		$(PKG_BUILD_DIR)/g3000t-extract-phy-fw.c -o $(PKG_BUILD_DIR)/g3000t-extract-phy-fw
	$(TARGET_CC) $(TARGET_CFLAGS) -std=gnu99 -Wall -Wextra -Werror \
		$(PKG_BUILD_DIR)/g3000t-zwave-probe.c -o $(PKG_BUILD_DIR)/g3000t-zwave-probe
endef

define Package/g3000t-tools/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/g3000t-gen-clm $(1)/usr/sbin/g3000t-gen-clm
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/g3000t-extract-phy-fw $(1)/usr/sbin/g3000t-extract-phy-fw
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/g3000t-zwave-probe $(1)/usr/sbin/g3000t-zwave-probe
endef

$(eval $(call BuildPackage,g3000t-tools))
