# SPDX-License-Identifier: GPL-2.0-or-later
include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/image.mk

define Device/Default
  PROFILES = $$(DEVICE_NAME)
  KERNEL_NAME := Image
  KERNEL := kernel-bin | gzip
  # Must NOT overlap U-Boot loadaddr (0x08000000) or ATF BL31 (0x00000000..0x00100000)
  KERNEL_LOADADDR := 0x02000000
  KERNEL_ENTRY := 0x02000000
  DEVICE_DTS_DIR := ../dts
  KERNEL_INITRAMFS_SUFFIX := -recovery.itb
  KERNEL_INITRAMFS = kernel-bin | gzip | \
	      fit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb with-initrd | pad-to 128k
  FILESYSTEMS := squashfs
  IMAGES := sysupgrade.itb
  IMAGE/sysupgrade.itb = append-kernel | \
	      fit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb external-static-with-rootfs | \
	      append-metadata
endef

define Device/tianyi_tewa_1108v
  DEVICE_VENDOR := Tianyi
  DEVICE_MODEL := TEWA-1108V
  DEVICE_VARIANT := 2.5G
  SUPPORTED_DEVICES := tianyi,tewa-1108v ty,tewa-1108v
  DEVICE_DTS := bcm6856-tianyi-tewa-1108v
  DEVICE_PACKAGES := kmod-i2c-core i2c-tools ethtool
endef
TARGET_DEVICES += tianyi_tewa_1108v

# Pre-compress static LuCI assets (>1 KiB) directly into read-only squashfs
# so uhttpd serves <file>.gz with Content-Encoding: gzip (zero overlay waste).
define Image/mkfs/squashfs-common
	if [ -d "$(call mkfs_target_dir,$(1))/www/luci-static" ]; then \
		find "$(call mkfs_target_dir,$(1))/www/luci-static" -type f \
			\( -name '*.js' -o -name '*.css' -o -name '*.svg' \) \
			-size +1024c \
			-exec sh -c 'for f in "$$@"; do gzip -9nc "$$f" > "$$f.gz" && touch -r "$$f" "$$f.gz"; done' _ {} + ; \
	fi
	$(STAGING_DIR_HOST)/bin/mksquashfs4 $(call mkfs_target_dir,$(1)) $@ \
		-nopad -noappend -root-owned \
		-comp $(SQUASHFSCOMP) $(SQUASHFSOPT)
endef

$(eval $(call BuildImage))
