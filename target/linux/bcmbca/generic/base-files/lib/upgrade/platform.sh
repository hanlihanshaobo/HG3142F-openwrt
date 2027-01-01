# SPDX-License-Identifier: GPL-2.0-or-later
RAMFS_COPY_BIN='fitblk fit_check_sign'

REQUIRE_IMAGE_METADATA=1

bcmbca_fit_layout() {
	case "$(board_name)" in
	tianyi,tewa-1108v|ty,tewa-1108v|fiberhome,hg5382a3|fh,hg5382a3|sony,nsd-g3000t)
		return 0 ;;
	esac
	local prop=/proc/device-tree/chosen/openwrt,ubi-fit-volume
	[ -r "$prop" ] && [ "$(tr -d '\000' < "$prop")" = owrt ] || return 1
	# Check the actual target that fit_do_upgrade will use, not just the
	# presence of a similarly named volume somewhere on the device.
	local ubi CI_METHOD="" CI_KERNPART="" CI_UBIPART=""
	export_fitblk_bootdev
	[ "$CI_METHOD" = ubi ] && [ "$CI_KERNPART" = owrt ] || return 1
	case "$CI_UBIPART" in image|kfs_1) ;; *) return 1 ;; esac
	ubi="$(nand_find_ubi "$CI_UBIPART")"
	[ -n "$ubi" ] && [ -n "$(nand_find_volume "$ubi" owrt)" ]
}

platform_check_image() {
	[ "$#" -eq 1 ] && bcmbca_fit_layout || return 1
	fit_check_image "$1"
}

platform_do_upgrade() {
	bcmbca_fit_layout || return 1
	# Protect FLD bootfs, uboot, uboot_env and factory against ubiformat.
	if [ -z "$(nand_find_ubi image)" ] && [ -z "$(nand_find_ubi kfs_1)" ]; then
		echo "Refusing sysupgrade: UBI device on image/kfs_1 is not attached!" >&2
		return 1
	fi
	export CI_ROOTPART="owrt"
	export UPGRADE_OPT_ADD_PROVISIONING=0
	fit_do_upgrade "$1"
}
