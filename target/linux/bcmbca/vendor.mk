# SPDX-License-Identifier: GPL-2.0-only
VENDOR_DIR := $(TOPDIR)/vendor

define BuildTarget
  .PHONY: prepare compile install clean download
  download:

  prepare:
	cd $(VENDOR_DIR) && sha256sum -c SHA256SUMS
	mkdir -p $(LINUX_DIR)/user_headers
	$(CP) $(VENDOR_DIR)/bootfs1-vendor.fit $(KERNEL_BUILD_DIR)/bootfs1.fit
	$(CP) $(PLATFORM_DIR)/config-4.19 $(LINUX_DIR)/.config
	: > $(LINUX_DIR)/modules.builtin
	sha256sum $(VENDOR_DIR)/SHA256SUMS | cut -c1-32 > $(LINUX_DIR)/.vermagic

  compile: prepare
	test -f $(TOOLCHAIN_DIR)/include/linux/version.h
	ln -sfn $(TOOLCHAIN_DIR)/include $(LINUX_DIR)/user_headers/include
	+$$(MAKE) -C image compile TARGET_BUILD=

  install: compile
	+$$(MAKE) -C image install TARGET_BUILD=

  clean:
	rm -rf $(KERNEL_BUILD_DIR)
endef
