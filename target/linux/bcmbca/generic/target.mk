# SPDX-License-Identifier: GPL-2.0-or-later
ARCH:=aarch64
BOARDNAME:=BCM6856 / BCM6858 (ARM64)
CPU_TYPE:=cortex-a53
FEATURES+=nand squashfs usb
DEFAULT_PACKAGES+=ubi-utils nand-utils fitblk
KERNELNAME:=Image
