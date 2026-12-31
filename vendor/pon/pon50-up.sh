#!/bin/sh
# HG3142F 的 GPON 试验入口。先确认只读槽位和依赖，再操作驱动。
set -e

fail() {
	echo "PON: $*" >&2
	exit 1
}

stage() {
	echo "PON: $1"
	echo "PON: $1" >/dev/console 2>/dev/null || :
}

load() {
	local module="${1##*/}"
	[ ! -d "/sys/module/${module%.ko}" ] || return 0
	stage "$module"
	insmod "$@"
}

V=/tmp/v
LIB=$V/lib/modules/4.19.235/extra
FHLIB=$V/fhrom/lib
FHROM=$V/fhrom

[ "$(uname -r)" = 4.19.235 ] || fail 'kernel mismatch'
[ "$(cat /sys/class/ubi/ubi0_6/name)" = rootfs2 ] || fail 'missing rootfs2'
[ -b /dev/ubiblock0_6 ] || fail 'missing ubiblock0_6'
mkdir -p "$V"
if ! grep -q " $V " /proc/mounts; then
	mount -t squashfs -o ro,nodev,nosuid /dev/ubiblock0_6 "$V"
fi
grep -q "^/dev/ubiblock0_6 $V squashfs ro[, ]" /proc/mounts || fail 'unexpected mount'
for name in bcm_pondrv bcmvlan bcm_ingqos pktflow rdpa_cmd bcmmcast bcmgpon \
	wantypedet gponstack gpontrx; do
	[ -s "$LIB/$name.ko" ] || fail "missing $name.ko"
done
for name in fhdrv_kdrv_board fhdrv_kdrv_board_impl fhdrv_kdrv_board_impl2 \
	fhdrv_kdrv_board_impl3 os_linux_pango_50h fsl_core_pango_50h \
	fhdrv_pon_init fhdrv_gpon_drv fhdrv_eth_drv; do
	[ -s "$FHLIB/$name.ko" ] || fail "missing $name.ko"
done
for path in "$V/lib/ld-linux.so.3" "$FHROM/bin/fhdrv_xpon_init" \
	"$V/lib/modules/4.19.235/kernel/drivers/usb/storage/usb-storage.ko" \
	"$FHROM/fpga/fttr_top_pango_50h.bin" "$FHROM/fpga/fttr_top_pango_100h.bin" \
	/root/pon/fhdrv_gpon_drv.ko; do
	[ -s "$path" ] || fail "missing $path"
done
[ "${1:-}" != --check ] || exit 0
mkdir -p /data
[ -e /fhrom ] || ln -s $FHROM /fhrom

# 2b. 让 fhdrv_xpon_init 能在 /lib/modules 找到 vendor 的 PON 模块
#     （vendor 的 extra 目录含 gponstack/gpontrx/bcmgpon 等，共 43 个）
mkdir -p /lib/modules/4.19.235/extra
grep -q " /lib/modules/4.19.235/extra " /proc/mounts || \
    mount --bind $LIB /lib/modules/4.19.235/extra 2>/dev/null

# 3. FPGA dir（bind 覆盖前先把两个 bitstream 拷出来）
mkdir -p /tmp/fpga
umount $FHROM/fpga 2>/dev/null || :
if [ ! -f /tmp/fpga/fttr_top_pango_50h.bin ]; then
    cp $FHROM/fpga/fttr_top_pango_50h.bin /tmp/fpga/ 2>/dev/null
    cp $FHROM/fpga/fttr_top_pango_100h.bin /tmp/fpga/ 2>/dev/null
fi
ln -sf fttr_top_pango_100h.bin /tmp/fpga/fttr_top_pango_100h_484.bin
mount --bind /tmp/fpga $FHROM/fpga

# 4. board/GPIO：impl 必须先于 impl2/impl3
if [ ! -d /sys/module/usb_storage ]; then
	load "$V/lib/modules/4.19.235/kernel/drivers/usb/storage/usb-storage.ko"
fi
load $FHLIB/fhdrv_kdrv_board.ko
load $FHLIB/fhdrv_kdrv_board_impl.ko
load $FHLIB/fhdrv_kdrv_board_impl2.ko
load $FHLIB/fhdrv_kdrv_board_impl3.ko

# 5. Pango 50h
load $FHLIB/os_linux_pango_50h.ko
load $FHLIB/fsl_core_pango_50h.ko

# 6. PON base chain（厂商顺序）
load $LIB/bcm_pondrv.ko
load $LIB/bcmvlan.ko DSCP2Pbits_Use3LSBs=0
load $LIB/bcm_ingqos.ko
load $LIB/pktflow.ko
load $LIB/rdpa_cmd.ko
load $LIB/bcmmcast.ko

# 7. patched fhdrv_gpon_drv（跳过 mcast blacklist 初始化，避免 panic）
if ! grep -q " $FHLIB/fhdrv_gpon_drv.ko " /proc/mounts; then
    mount --bind /root/pon/fhdrv_gpon_drv.ko $FHLIB/fhdrv_gpon_drv.ko
fi

# 8. vendor xpon init
stage fhdrv_xpon_init
# The first call can restart the board while setting RdpaWanType. Persist
# the last stage and the /data directory before entering the vendor stack.
sync
$V/lib/ld-linux.so.3 --library-path $V/lib:$FHROM/lib $FHROM/bin/fhdrv_xpon_init GPON

# 9. device node + ethernet driver
set -- $(grep fhdrv_pon_dev /proc/devices)
if [ -n "$1" ]; then
    rm -f /dev/fhdrv_pon_dev
    mknod /dev/fhdrv_pon_dev c $1 0
    chmod 664 /dev/fhdrv_pon_dev
fi
load $FHLIB/fhdrv_eth_drv.ko

# 10. bring up
ip link set gpondef up
stage 'gpondef up'
