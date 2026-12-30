# SPDX-License-Identifier: GPL-2.0-or-later
RAMFS_COPY_BIN='fitblk fit_check_sign'

REQUIRE_IMAGE_METADATA=1

platform_check_image() {
	local board=$(board_name)

	[ "$#" -gt 1 ] && return 1

	case "$board" in
	tianyi,tewa-1108v|\
	ty,tewa-1108v|\
	fiberhome,hg5382a3|\
	fh,hg5382a3|\
	sony,nsd-g3000t)
		fit_check_image "$1"
		;;
	*)
		echo "Unsupported board: $board" >&2
		return 1
		;;
	esac
}

platform_do_upgrade() {
	local board=$(board_name)

	case "$board" in
	tianyi,tewa-1108v|\
	ty,tewa-1108v|\
	fiberhome,hg5382a3|\
	fh,hg5382a3|\
	sony,nsd-g3000t)
		# Guard against destructive ubiformat of image/kfs_1 (protects FLD bootfs, uboot, uboot_env, factory)
		if [ -z "$(nand_find_ubi image)" ] && [ -z "$(nand_find_ubi kfs_1)" ]; then
			echo "Refusing sysupgrade: UBI device on image/kfs_1 is not attached!" >&2
			return 1
		fi
		export CI_ROOTPART="owrt"
		export UPGRADE_OPT_ADD_PROVISIONING=0
		fit_do_upgrade "$1"
		;;
	*)
		echo "Unsupported board: $board" >&2
		return 1
		;;
	esac
}
