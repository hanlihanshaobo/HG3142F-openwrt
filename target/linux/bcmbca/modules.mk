# SPDX-License-Identifier: GPL-2.0-or-later
#
# Target-specific kernel module packages for Broadcom BCMBCA

define KernelPackage/bcm6855-cfe2
  SUBMENU:=Network Devices
  TITLE:=BCM6855 CFE2 single-port Ethernet and read-only FIFO diagnostics
  DEPENDS:=@TARGET_bcmbca_armv7
  KCONFIG:=CONFIG_BCM6855_CFE2
  FILES:=$(LINUX_DIR)/drivers/net/ethernet/broadcom/bcm6855_cfe2/bcm6855_cfe2.ko \
         $(LINUX_DIR)/drivers/net/ethernet/broadcom/bcm6855_cfe2/bcm6855_cfe2_probe.ko
endef

$(eval $(call KernelPackage,bcm6855-cfe2))

define KernelPackage/brcmfmac-bcm43684
  SUBMENU:=Wireless Drivers
  TITLE:=Broadcom BCM43684 Wi-Fi 6 FullMAC PCIe driver (in-tree Linux 6.18)
  DEPENDS:=@TARGET_bcmbca_generic +@DRIVER_11AC_SUPPORT +@DRIVER_11AX_SUPPORT +wireless-regdb
  KCONFIG:= \
	CONFIG_WLAN=y \
	CONFIG_WLAN_VENDOR_BROADCOM=y \
	CONFIG_CFG80211 \
	CONFIG_CFG80211_CRDA_SUPPORT=y \
	CONFIG_CFG80211_DEFAULT_PS=y \
	CONFIG_CFG80211_CERTIFICATION_ONUS=y \
	CONFIG_CFG80211_DEVELOPER_WARNINGS=n \
	CONFIG_CFG80211_REQUIRE_SIGNED_REGDB=n \
	CONFIG_CFG80211_REG_CELLULAR_HINTS=n \
	CONFIG_CFG80211_REG_RELAX_NO_IR=n \
	CONFIG_CFG80211_DEBUGFS=n \
	CONFIG_CFG80211_WEXT=n \
	CONFIG_NL80211_TESTMODE=n \
	CONFIG_CFG80211_KUNIT_TEST=n \
	CONFIG_BRCMUTIL \
	CONFIG_BRCMSMAC=n \
	CONFIG_BRCMFMAC \
	CONFIG_BRCMFMAC_PCIE=y \
	CONFIG_BRCMFMAC_SDIO=n \
	CONFIG_BRCMFMAC_USB=n \
	CONFIG_BRCMDBG=y \
	CONFIG_BRCM_TRACING=n \
	CONFIG_VIRT_WIFI=n
  FILES:= \
	$(LINUX_DIR)/net/wireless/cfg80211.ko \
	$(LINUX_DIR)/drivers/net/wireless/broadcom/brcm80211/brcmutil/brcmutil.ko \
	$(LINUX_DIR)/drivers/net/wireless/broadcom/brcm80211/brcmfmac/brcmfmac.ko \
	$(LINUX_DIR)/drivers/net/wireless/broadcom/brcm80211/brcmfmac/bca/brcmfmac-bca.ko
  AUTOLOAD:=$(call AutoLoad,60,cfg80211 brcmutil brcmfmac brcmfmac-bca)
endef

define KernelPackage/brcmfmac-bcm43684/description
  Open-source in-tree Linux 6.18 Broadcom FullMAC (brcmfmac) PCIe driver with
  BCM43684B0 Wi-Fi 6 (802.11ax) BCA PCIe-IPC, HME, HWA iDMA, DHDHDR, and
  soft-doorbell MSI support for Broadcom BCM68580 gateways (Sony NSD-G3000T).
  Zero proprietary blobs are bundled; firmware and per-unit RF calibration
  NVRAM are loaded via standard Linux request_firmware() from /lib/firmware/brcm/.
endef

$(eval $(call KernelPackage,brcmfmac-bcm43684))
