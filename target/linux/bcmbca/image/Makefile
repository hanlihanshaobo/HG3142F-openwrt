# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/image.mk

# The vendor decompressor was tested with plain XZ, without the ARM BCJ filter.
SQUASHFSCOMP := xz -Xdict-size 128K

# The optional GPON driver belongs to the slot-2 runtime, not to the
# standalone LAN module package. It is never loaded by kmodloader.
define Image/Prepare
	$(INSTALL_DIR) $(TARGET_DIR)/root/pon
	$(INSTALL_BIN) $(TOPDIR)/vendor/pon/pon50-up.sh $(TARGET_DIR)/root/pon/
	$(INSTALL_DATA) $(TOPDIR)/vendor/pon/fhdrv_gpon_drv.ko $(TARGET_DIR)/root/pon/
endef

define Build/hgup
	python3 $(TOPDIR)/scripts/make_update_pkg.py --slot 1 \
		$(if $(filter full,$(1)),--bootfs $(IMAGE_KERNEL)) \
		--rootfs $(IMAGE_ROOTFS) -o $@
endef

define Device/Default
  PROFILES := Default $$(DEVICE_NAME)
  KERNEL_NAME := bootfs1.fit
  KERNEL := kernel-bin
  KERNEL_SUFFIX := -kernel.fit
  FILESYSTEMS := squashfs
  IMAGES := rootfs.bin slot1-full.pkg rootfs.pkg
  IMAGE/rootfs.bin := append-rootfs
  IMAGE/slot1-full.pkg := hgup full
  IMAGE/rootfs.pkg := hgup rootfs
endef

define Device/fiberhome_hg3142f
  DEVICE_VENDOR := FiberHome
  DEVICE_MODEL := HG3142F
  SUPPORTED_DEVICES := fiberhome,hg3142f
  DEVICE_PACKAGES := hg3142f-vendor hg3142f-cfgstore luci-app-hg3142f-pon
endef
TARGET_DEVICES += fiberhome_hg3142f

$(eval $(call BuildImage))
