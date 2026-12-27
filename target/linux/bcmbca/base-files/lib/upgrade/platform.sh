# SPDX-License-Identifier: GPL-2.0-or-later
RAMFS_COPY_BIN='fitblk fit_check_sign'

REQUIRE_IMAGE_METADATA=1

platform_check_image() {
	local board=$(board_name)

	[ "$#" -gt 1 ] && return 1

	case "$board" in
	tianyi,tewa-1108v|\
	ty,tewa-1108v)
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
	ty,tewa-1108v)
		export CI_ROOTPART="owrt"
		fit_do_upgrade "$1"
		;;
	*)
		echo "Unsupported board: $board" >&2
		return 1
		;;
	esac
}
