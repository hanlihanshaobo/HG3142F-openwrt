# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/image.mk

define Device/Default
  PROFILES = $$(DEVICE_NAME)
  KERNEL_NAME := Image
  KERNEL := kernel-bin | gzip
  KERNEL_LOADADDR := 0x08000000
  KERNEL_ENTRY := 0x08000000
  DEVICE_DTS_DIR := ../dts
  KERNEL_INITRAMFS_SUFFIX := -recovery.itb
  KERNEL_INITRAMFS = kernel-bin | gzip | \
	      fit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb with-initrd | pad-to 128k
  FILESYSTEMS := squashfs
  IMAGES := sysupgrade.itb
  IMAGE/sysupgrade.itb = append-kernel | \
	      fit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb external-static-with-rootfs | \
	      pad-rootfs | append-metadata
endef

# Core RTL9617C platform packages (PON/PE hardware control & IPTV multicast proxy).
# Optional LuCI apps, themes, translations, debug tools, and proxy kmods belong in .config.
RTL9617C_COMMON_PACKAGES := \
	omcproxy rtl9617c-pon-control rtl9617c-pe-offload

RTL9617C_WIFI_PACKAGES := \
	wpad-mbedtls kmod-rtw89-8852ce kmod-rtw89-8192xbe kmod-rtl9617c-wfo

RTL9617C_FXS_PACKAGES := \
	audio-support kmod-rtl9617c-fxs rtl9617c-fxs-tools

# Cane/Pango FPGA boards extract top.bin from factory SquashFS via sqfscat.
RTL9617C_TYFZA1_FPGA_PACKAGES := \
	squashfs-tools-unsquashfs

define Device/youhua_pt1500_h10_2p5g
  DEVICE_VENDOR := Youhua
  DEVICE_MODEL := PT1500-H10
  DEVICE_VARIANT := 2.5G
  SUPPORTED_DEVICES := youhua,pt1500-h10-2p5g
  DEVICE_DTS := rtl9617c-pt1500-h10-2p5g
  DEVICE_PACKAGES := $(RTL9617C_COMMON_PACKAGES) $(RTL9617C_FXS_PACKAGES)
endef
TARGET_DEVICES += youhua_pt1500_h10_2p5g

define Device/youhua_pt1500_h01_2p5g
  DEVICE_VENDOR := Youhua
  DEVICE_MODEL := PT1500-H01
  DEVICE_VARIANT := 2.5G
  SUPPORTED_DEVICES := youhua,pt1500-h01-2p5g
  DEVICE_DTS := rtl9617c-pt1500-h01-2p5g
  DEVICE_PACKAGES := $(RTL9617C_COMMON_PACKAGES)
endef
TARGET_DEVICES += youhua_pt1500_h01_2p5g

define Device/youhua_pt1570_h10_cu_2p5g
  DEVICE_VENDOR := Youhua
  DEVICE_MODEL := PT1570-H10-CU
  DEVICE_VARIANT := 2.5G
  SUPPORTED_DEVICES := youhua,pt1570-h10-cu-2p5g
  DEVICE_DTS := rtl9617c-pt1570-h10-cu
  DEVICE_PACKAGES := $(RTL9617C_COMMON_PACKAGES) $(RTL9617C_WIFI_PACKAGES) $(RTL9617C_FXS_PACKAGES)
endef
TARGET_DEVICES += youhua_pt1570_h10_cu_2p5g

define Device/youhua_pt1570_h10_ct_2p5g
  DEVICE_VENDOR := Youhua
  DEVICE_MODEL := PT1570-H10-CT
  DEVICE_VARIANT := 2.5G
  SUPPORTED_DEVICES := youhua,pt1570-h10-ct-2p5g
  DEVICE_DTS := rtl9617c-pt1570-h10-ct
  DEVICE_PACKAGES := $(RTL9617C_COMMON_PACKAGES) $(RTL9617C_WIFI_PACKAGES) $(RTL9617C_FXS_PACKAGES)
endef
TARGET_DEVICES += youhua_pt1570_h10_ct_2p5g

define Device/tianyi_tyfza1_2p5g
  DEVICE_VENDOR := Tianyi
  DEVICE_MODEL := TYFZA1
  DEVICE_VARIANT := 2.5G
  SUPPORTED_DEVICES := tianyi,tyfza1-2p5g
  DEVICE_DTS := rtl9617c-tianyi-tyfza1-2p5g
  DEVICE_PACKAGES := $(RTL9617C_COMMON_PACKAGES) $(RTL9617C_WIFI_PACKAGES) $(RTL9617C_FXS_PACKAGES) $(RTL9617C_TYFZA1_FPGA_PACKAGES)
endef
TARGET_DEVICES += tianyi_tyfza1_2p5g

define Device/tianyi_tyfza1_4ge
  DEVICE_VENDOR := Tianyi
  DEVICE_MODEL := TYFZA1
  DEVICE_VARIANT := 4GE
  SUPPORTED_DEVICES := tianyi,tyfza1-4ge
  DEVICE_DTS := rtl9617c-tianyi-tyfza1-4ge
  DEVICE_PACKAGES := $(RTL9617C_COMMON_PACKAGES) $(RTL9617C_WIFI_PACKAGES) $(RTL9617C_FXS_PACKAGES) $(RTL9617C_TYFZA1_FPGA_PACKAGES)
endef
TARGET_DEVICES += tianyi_tyfza1_4ge

define Device/tianyi_tyfza1_2p5g_asic
  DEVICE_VENDOR := Tianyi
  DEVICE_MODEL := TYFZA1
  DEVICE_VARIANT := 2.5G ASIC
  SUPPORTED_DEVICES := tianyi,tyfza1-2p5g-asic
  DEVICE_DTS := rtl9617c-tianyi-tyfza1-2p5g-asic
  DEVICE_PACKAGES := $(RTL9617C_COMMON_PACKAGES) $(RTL9617C_WIFI_PACKAGES) $(RTL9617C_FXS_PACKAGES)
endef
TARGET_DEVICES += tianyi_tyfza1_2p5g_asic

define Device/tianyi_tyfza1_4ge_asic
  DEVICE_VENDOR := Tianyi
  DEVICE_MODEL := TYFZA1
  DEVICE_VARIANT := 4GE ASIC
  SUPPORTED_DEVICES := tianyi,tyfza1-4ge-asic
  DEVICE_DTS := rtl9617c-tianyi-tyfza1-4ge-asic
  DEVICE_PACKAGES := $(RTL9617C_COMMON_PACKAGES) $(RTL9617C_WIFI_PACKAGES) $(RTL9617C_FXS_PACKAGES)
endef
TARGET_DEVICES += tianyi_tyfza1_4ge_asic

define Device/tianyi_tyfca1_2p5g
  DEVICE_VENDOR := Tianyi
  DEVICE_MODEL := TYFCA1
  DEVICE_VARIANT := 2.5G
  SUPPORTED_DEVICES := tianyi,tyfca1-2p5g
  DEVICE_DTS := rtl9617c-tianyi-tyfca1-2p5g
  DEVICE_PACKAGES := $(RTL9617C_COMMON_PACKAGES) $(RTL9617C_WIFI_PACKAGES)
endef
TARGET_DEVICES += tianyi_tyfca1_2p5g

define Device/youhua_pt1570_r10_4ge
  DEVICE_VENDOR := Youhua
  DEVICE_MODEL := PT1570-R10
  DEVICE_VARIANT := 4GE
  SUPPORTED_DEVICES := youhua,pt1570-r10-4ge
  DEVICE_DTS := rtl9617c-pt1570-r10-4ge
  DEVICE_PACKAGES := $(RTL9617C_COMMON_PACKAGES) $(RTL9617C_WIFI_PACKAGES)
endef
TARGET_DEVICES += youhua_pt1570_r10_4ge

$(eval $(call BuildImage))
