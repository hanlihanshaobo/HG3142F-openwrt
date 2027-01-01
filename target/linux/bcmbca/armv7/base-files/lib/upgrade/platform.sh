# SPDX-License-Identifier: GPL-2.0-or-later
platform_check_image() {
	echo "BCM6855: only U-Boot RAM boot is supported" >&2
	return 1
}

platform_do_upgrade() {
	return 1
}
