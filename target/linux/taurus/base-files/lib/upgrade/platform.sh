RAMFS_COPY_BIN='fitblk fit_check_sign'

REQUIRE_IMAGE_METADATA=1

platform_check_image() {
	local board=$(board_name)

	[ "$#" -gt 1 ] && return 1

	case "$board" in
	youhua,pt1500-h10-2p5g|\
	youhua,pt1500-h01-2p5g|\
	youhua,pt1570-h10-cu-2p5g|\
	youhua,pt1570-h10-ct-2p5g|\
	youhua,pt1570-r10-4ge|\
	tianyi,tyfza1-2p5g|\
	tianyi,tyfza1-4ge|\
	tianyi,tyfza1-2p5g-asic|\
	tianyi,tyfza1-4ge-asic|\
	tianyi,tyfca1-2p5g)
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
	youhua,pt1500-h10-2p5g|\
	youhua,pt1500-h01-2p5g|\
	youhua,pt1570-h10-cu-2p5g|\
	youhua,pt1570-h10-ct-2p5g|\
	youhua,pt1570-r10-4ge|\
	tianyi,tyfza1-2p5g|\
	tianyi,tyfza1-4ge|\
	tianyi,tyfza1-2p5g-asic|\
	tianyi,tyfza1-4ge-asic|\
	tianyi,tyfca1-2p5g)
		fit_do_upgrade "$1"
		;;
	*)
		echo "Unsupported board: $board" >&2
		return 1
		;;
	esac
}
