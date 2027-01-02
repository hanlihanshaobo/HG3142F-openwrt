# SPDX-License-Identifier: GPL-2.0-or-later
include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/image.mk

ifeq ($(SUBTARGET),armv7)

# The original BCM68552 bootfs also contains ATF and U-Boot. Only boot an
# independent FIT with the OEM bootloader's configuration and node names.
define Device/Default
  PROFILES = $$(DEVICE_NAME)
  KERNEL_NAME := zImage
  KERNEL := kernel-bin
  KERNEL_LOADADDR := 0x01000000
  KERNEL_ENTRY := 0x01000000
  DEVICE_DTS_DIR := ../dts
  DEVICE_DTS_CONFIG := conf@1
  DEVICE_DTS_DELIMITER := @
  KERNEL_INITRAMFS_SUFFIX := -recovery.itb
  KERNEL_INITRAMFS = kernel-bin | \
	      fit none $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb | check-size 15360k
  IMAGES :=
endef

define Device/fiberhome_hg3142f
  DEVICE_VENDOR := FiberHome
  DEVICE_MODEL := HG3142F
  SUPPORTED_DEVICES := fiberhome,hg3142f
  DEVICE_DTS := bcm6855-fiberhome-hg3142f
  DEVICE_PACKAGES := ethtool
endef
TARGET_DEVICES += fiberhome_hg3142f

else ifeq ($(SUBTARGET),generic)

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
  DEVICE_PACKAGES := kmod-i2c-core i2c-tools ethtool uboot-envtools
endef
TARGET_DEVICES += tianyi_tewa_1108v

define Device/fiberhome_hg5382a3
  DEVICE_VENDOR := FiberHome
  DEVICE_MODEL := HG5382A3
  DEVICE_VARIANT := 2.5G
  SUPPORTED_DEVICES := fiberhome,hg5382a3 fh,hg5382a3
  DEVICE_DTS := bcm6856-fiberhome-hg5382a3
  DEVICE_PACKAGES := kmod-i2c-core i2c-tools ethtool uboot-envtools \
	kmod-usb3 kmod-usb2 kmod-usb-ohci \
	kmod-usb-storage kmod-usb-storage-uas kmod-usb-ledtrig-usbport
endef
TARGET_DEVICES += fiberhome_hg5382a3

define Device/sony_nsd_g3000t
  DEVICE_VENDOR := Sony
  DEVICE_MODEL := NSD-G3000T
  DEVICE_VARIANT := 10G
  SUPPORTED_DEVICES := sony,nsd-g3000t
  DEVICE_DTS := bcm6858-sony-g3000t
  DEVICE_PACKAGES := kmod-i2c-core i2c-tools ethtool uboot-envtools kmod-usb3 \
	kmod-brcmfmac-bcm43684 wpad-openssl hostapd-utils wifi-scripts \
	iw iwinfo rpcd-mod-iwinfo wireless-regdb \
	g3000t-tools kmod-btusb bluez-utils bluez-daemon ser2net
endef
TARGET_DEVICES += sony_nsd_g3000t

endif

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
