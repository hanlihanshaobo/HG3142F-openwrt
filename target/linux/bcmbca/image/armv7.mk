# SPDX-License-Identifier: GPL-2.0-or-later
# bootfs contains the OEM boot chain. Never generate a slot/sysupgrade image.
define Device/Default
  PROFILES = $$(DEVICE_NAME)
  DEVICE_DTS_DIR := ../dts
  KERNEL_NAME := zImage
  KERNEL := kernel-bin
  KERNEL_LOADADDR := 0x01000000
  KERNEL_ENTRY := 0x01000000
  DEVICE_DTS_CONFIG := conf@1
  DEVICE_DTS_DELIMITER := @
  KERNEL_INITRAMFS_SUFFIX := -recovery.itb
  KERNEL_INITRAMFS = kernel-bin | fit none $$(KDIR)/image-$$(DEVICE_DTS).dtb | check-size 15360k
  IMAGES :=
endef

define Device/fiberhome_hg3142f
  DEVICE_VENDOR := FiberHome
  DEVICE_MODEL := HG3142F
  DEVICE_DTS := bcm6855-fiberhome-hg3142f
  SUPPORTED_DEVICES := fiberhome,hg3142f fiberhome,mb4784w
  DEVICE_PACKAGES := kmod-bcm6855-cfe2 kmod-bcm6855-reboot
endef
TARGET_DEVICES += fiberhome_hg3142f
