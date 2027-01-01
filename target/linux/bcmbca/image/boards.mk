# SPDX-License-Identifier: GPL-2.0-or-later
# A new bcm685[68]-vendor-model.dts gets a native target profile. Keep the
# original profiles explicit: they have aliases, package lists and flash layouts.
bcmbca_known := bcm6856-fiberhome-hg5382a3 bcm6856-tianyi-tewa-1108v bcm6858-sony-g3000t
bcmbca_stems := $(basename $(notdir $(wildcard ../dts/bcm6856-*.dts ../dts/bcm6858-*.dts)))
bcmbca_boards := $(filter-out $(bcmbca_known),$(bcmbca_stems))

bcmbca_id = $(patsubst bcm6858-%,%,$(patsubst bcm6856-%,%,$(1)))
bcmbca_vendor = $(firstword $(subst -, ,$(call bcmbca_id,$(1))))
bcmbca_model = $(patsubst $(call bcmbca_vendor,$(1))-%,%,$(call bcmbca_id,$(1)))
bcmbca_profile = $(subst -,_,$(call bcmbca_id,$(1)))

define Device/bcmbca-dts
  DEVICE_VENDOR := $(call bcmbca_vendor,$(1))
  DEVICE_MODEL := $(call bcmbca_model,$(1))
  DEVICE_DTS := $(1)
  SUPPORTED_DEVICES := $(call bcmbca_vendor,$(1)),$(call bcmbca_model,$(1))
  DEVICE_PACKAGES := kmod-i2c-core i2c-tools ethtool
  # Recovery by default. Only opt in on the matching U-Boot/UBI layout.
  IMAGES := $(if $(shell grep -E '^[[:space:]]*openwrt,ubi-fit-volume[[:space:]]*=[[:space:]]*"owrt";' ../dts/$(1).dts),sysupgrade.itb)
endef

define Register/bcmbca-dts
  ifneq ($$(filter $(call bcmbca_profile,$(1)),$$(TARGET_DEVICES)),)
    $$(error Duplicate BCMBCA profile: $(1))
  endif
  define Device/$(call bcmbca_profile,$(1))
    $$(call Device/bcmbca-dts,$(1))
  endef
  TARGET_DEVICES += $(call bcmbca_profile,$(1))
endef
$(foreach stem,$(bcmbca_boards),$(eval $(call Register/bcmbca-dts,$(stem))))
