<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# 为 BCM6856 / BCM6858 增加板型

只要板子能复用 `generic` 的 ARM64 内核、XRDP 驱动和 FIT 启动方式，在
`target/linux/bcmbca/dts/` 新增一份完整设备树即可生成可选机型及内存启动镜像。
原有三款机型继续使用各自的软件包列表和兼容别名。HG3142F 使用独立的 `armv7` 子目标。

## 示例

1. 从同 SoC 且 PHY 接线最接近的文件开始：
   [BCM6856](dts/bcm6856-tianyi-tewa-1108v.dts) 或 [BCM6858](dts/bcm6858-sony-g3000t.dts)。
   命名为 `bcm6856-acme-gateway-v2.dts` 或 `bcm6858-厂商-型号.dts`。
   厂商使用小写英文字母和数字，型号还可使用连字符。两个 SoC 间的厂商与型号组合必须唯一。
2. 修改根节点的 `model`、第一项 `compatible` 和 `/chosen`。以下是 BCM6856 示例片段：

```dts
/ {
	model = "Acme Gateway V2";
	compatible = "acme,gateway-v2", "brcm,bcm96856", "brcm,bcm6856", "brcm,bcmbca";

	chosen {
		openwrt,lan-ports = "eth0", "eth1", "eth2";
		openwrt,wan-port = "eth3";
	};
};
```

`openwrt,lan-ports` 是必填的字符串列表；没有 WAN 时省略 `openwrt,wan-port`。
`generic/base-files/etc/board.d/02_network` 读取这两项。BCM6858 请保留其自身的 SoC 兼容串。
核对串口、内存、保留区、端口顺序、PHY 地址、MDIO、复位极性、LED、看门狗和分区。
优先使用 `gpio-leds` 和设备树触发器。移除不适用的外设和启动参数。
首次内存测试应禁用未经核实的 NAND，避免挂载原厂卷。

3. 在已经安装 feeds 的源码根目录运行：

```sh
bash scripts/bcmbca-config.sh bcm6856-acme-gateway-v2
make -j"$(nproc)"
```

也可通过 `make menuconfig` 选择 `Broadcom BCMBCA → BCM6856 / BCM6858 (ARM64)`，
或在 GitHub Actions 中输入相同的 DTS 名。`image/boards.mk` 会注册
`CONFIG_TARGET_bcmbca_generic_DEVICE_acme_gateway_v2`，默认生成
`bin/targets/bcmbca/generic/*-acme_gateway_v2-initramfs-recovery.itb`。选型脚本会覆盖 `.config`。

## 持久升级条件

自动注册的机型默认只生成恢复 FIT。只有在确认 U-Boot、分区表、备份与恢复路径、
`/chosen/rootdisk` 指向的 `owrt` 卷全部匹配后，才可在 `chosen` 内单独写一行
`openwrt,ubi-fit-volume = "owrt";` 生成 `sysupgrade.itb`。运行时还要求 `rootdisk`
解析为已挂载的 `image` 或 `kfs_1` UBI 分区内已有的 `owrt` 卷。新板不自动创建或扩展 `rootfs_data`。

需要新 PHY 驱动、不同 Runner 协议、专用校准程序、特殊升级流程或额外软件包的机型，
还需补充相应实现或配置。自动注册仅覆盖构建与通用网络配置，仍需逐板验证硬件。

运行 `bash scripts/test-bcmbca.sh` 可在临时目录验证两个架构的机型隔离、DTS 自动发现、
重名检测、LAN/WAN 默认配置和升级保护。测试使用模拟的设备树属性与 UBI 查询，不访问实际设备。
