#!/bin/sh
# B1-b PON bring-up（移植自 B1-a 已验证的 pon50-up.sh）
# 适配：21.02 用户态、patched ko 放 /root/pon/
set -x

V=/tmp/v
LIB=$V/lib/modules/4.19.235/extra
FHLIB=$V/fhrom/lib
FHROM=$V/fhrom

# 1. scratchpad
mkdir -p /data

# 2. vendor rootfs (slot 2) 只读挂载
mkdir -p $V
grep -q " $V " /proc/mounts || mount -t squashfs -o ro /dev/ubiblock0_6 $V
[ -e /fhrom ] || ln -s $FHROM /fhrom

# 2b. 让 fhdrv_xpon_init 能在 /lib/modules 找到 vendor 的 PON 模块
#     （vendor 的 extra 目录含 gponstack/gpontrx/bcmgpon 等，共 43 个）
mkdir -p /lib/modules/4.19.235/extra
grep -q " /lib/modules/4.19.235/extra " /proc/mounts || \
    mount --bind $LIB /lib/modules/4.19.235/extra 2>/dev/null

# 3. FPGA dir（bind 覆盖前先把两个 bitstream 拷出来）
mkdir -p /tmp/fpga
umount $FHROM/fpga 2>/dev/null
if [ ! -f /tmp/fpga/fttr_top_pango_50h.bin ]; then
    cp $FHROM/fpga/fttr_top_pango_50h.bin /tmp/fpga/ 2>/dev/null
    cp $FHROM/fpga/fttr_top_pango_100h.bin /tmp/fpga/ 2>/dev/null
fi
ln -sf fttr_top_pango_100h.bin /tmp/fpga/fttr_top_pango_100h_484.bin
mount --bind /tmp/fpga $FHROM/fpga

# 4. board/GPIO：impl 必须先于 impl2/impl3
insmod $V/lib/modules/4.19.235/kernel/drivers/usb/storage/usb-storage.ko 2>/dev/null
insmod $FHLIB/fhdrv_kdrv_board.ko
insmod $FHLIB/fhdrv_kdrv_board_impl.ko
insmod $FHLIB/fhdrv_kdrv_board_impl2.ko
insmod $FHLIB/fhdrv_kdrv_board_impl3.ko

# 5. Pango 50h
insmod $FHLIB/os_linux_pango_50h.ko
insmod $FHLIB/fsl_core_pango_50h.ko

# 6. PON base chain（厂商顺序）
insmod $LIB/bcm_pondrv.ko
insmod $LIB/bcmvlan.ko DSCP2Pbits_Use3LSBs=0
insmod $LIB/bcm_ingqos.ko
insmod $LIB/pktflow.ko
insmod $LIB/rdpa_cmd.ko
insmod $LIB/bcmmcast.ko

# 7. patched fhdrv_gpon_drv（跳过 mcast blacklist 初始化，避免 panic）
if [ -f /root/pon/fhdrv_gpon_drv.ko ]; then
    mount --bind /root/pon/fhdrv_gpon_drv.ko $FHLIB/fhdrv_gpon_drv.ko
fi

# 8. vendor xpon init
$V/lib/ld-linux.so.3 --library-path $V/lib:$FHROM/lib $FHROM/bin/fhdrv_xpon_init GPON

# 9. device node + ethernet driver
set -- $(grep fhdrv_pon_dev /proc/devices)
if [ -n "$1" ]; then
    rm -f /dev/fhdrv_pon_dev
    mknod /dev/fhdrv_pon_dev c $1 0
    chmod 664 /dev/fhdrv_pon_dev
fi
[ -d /sys/module/fhdrv_eth_drv ] || insmod $FHLIB/fhdrv_eth_drv.ko

# 10. bring up
ip link set gpondef up 2>/dev/null

echo "=== pon50-up done ==="
cat /proc/driver/fh_fpga_loaded 2>/dev/null
cat /proc/driver/fhdrv_kdrv_fpga_id 2>/dev/null
ip -o link show gpondef 2>/dev/null
lsmod | grep -E 'fhdrv_gpon|fhdrv_pon_init|bcmgpon|gponstack|pondrv|pktflow' || true
