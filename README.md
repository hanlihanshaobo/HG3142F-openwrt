# HG3142F-openwrt

烽火 **HG3142F**（ONU 光猫，Broadcom **BCM6855x** / `bcm96855`）的 OpenWrt 适配仓库。

基于 **openwrt/openwrt 主线（锁定提交）** + `port/overlay` 叠层，GitHub Actions 在线构建。工程结构参考了几个已成功的光猫移植项目（见下方「参考项目」）。

> U-Boot / 引导程序工作在独立仓库：[**HG3142F-uboot**](https://github.com/hanlihanshaobo/HG3142F-uboot)

---

## 当前主线：Linux 6.18.60

`main` 使用 OpenWrt SNAPSHOT `5fb9d9c` 和 CFE2 单口驱动。原 4.19 源码保存在
[`archive/4.19-6f4ba84`](https://github.com/hanlihanshaobo/HG3142F-openwrt/tree/archive/4.19-6f4ba84)。

[Actions #117](https://github.com/hanlihanshaobo/HG3142F-openwrt/actions/runs/53170412059)
生成的 `hg3142f-cfe2-full.itb` 已在 HG3142F 上通过 U-Boot 启动、正常重启和断电冷启动测试。
单个千兆 LAN 口、DHCP、LuCI 和 SSH 均已验证。管理地址 `192.168.1.1`，
串口执行 `cat /tmp/hg618-password` 查看本次启动的 root 密码。

**使用限制：** U-Boot 从 Flash 读取独立 FIT，Linux 使用内置 initramfs，重启会重置配置和密码。
当前只有 CPU0 在线，尚不支持多口交换和 PON。详见 [CFE2 驱动与实测](port/docs/CFE2-LAN.md)。

> **刷写警告：** 该 FIT 不包含厂商启动链。禁止覆盖 `bootfs1`、`bootfs2` 或通过 `sysupgrade` 刷写。

## 硬件（实测）

| 项目 | 值 |
|---|---|
| SoC | Broadcom BCM6855x（`brcm,bcm96855`，BCMCA 家族，3×Cortex-A7） |
| 内存 / 闪存 | 512 MiB DDR / 256 MiB NAND（128 KiB 擦除块） |
| 引导 | **U-Boot 2019.07**（Broadcom 定制，SPL+TPL+DDR+FIT） |
| 原厂内核 | Linux 4.19.235，Buildroot 2021.02.4 |
| 分区 | loader 2M / image 164M(UBI 双槽) / ipg 87M / factory 2M |

完整证据链见 [`port/docs/HARDWARE.md`](port/docs/HARDWARE.md)，移植路线与风险见 [`port/docs/PORTING-PLAN.md`](port/docs/PORTING-PLAN.md)。
当前驱动源码位于 [`port/overlay/package/kernel/hg-cfe2/`](port/overlay/package/kernel/hg-cfe2/)。

## 目录结构

```
.github/workflows/
  build-openwrt.yml       # 拉 openwrt 主线 + 叠 port/overlay + 构建 + 发 Release
port/
  sources.lock.json       # 上游源码与设备信息（pin 提交，保证可复现）
  scripts/prepare.sh      # 拉源码 + 叠 overlay + 打补丁
  configs/mb4784w.config  # 设备 .config 片段
  overlay/                # 直接覆盖到 openwrt 源码树
    target/linux/bcmbca/  # 自建 target：Makefile / image / dts / base-files
  patches/                # 对 openwrt 源码的补丁（当前为空）
  docs/                   # 硬件事实、移植计划
```

## 构建

在 Actions 页面选择 `Build OpenWrt firmware` → `Run workflow` → `main`，保持 `module_only` 关闭。
完成后从 `openwrt-mb4784w-<运行编号>` 下载 `hg3142f-cfe2-full.itb` 和 `SHA256SUMS`。

本地复现：

```sh
sh port/scripts/prepare.sh sources/openwrt
cd sources/openwrt
./scripts/feeds update -a && ./scripts/feeds install -a
cp ../../port/configs/mb4784w.config .config
make defconfig
make -j$(nproc) V=s
cd ../..
bash port/scripts/cfe2-fit.sh
```

完整 FIT：`out/hg3142f-cfe2-full.itb`。

## 参考项目

| 项目 | 复用什么 |
|---|---|
| [LeoooChen/PonWRT-TYFZA1](https://github.com/LeoooChen/PonWRT-TYFZA1) | 仓库结构（`port/overlay` + Actions + base-files/uci-defaults）、原厂数据迁移思路 |
| [LeoooChen/U-Boot-TYFZA1](https://github.com/LeoooChen/U-Boot-TYFZA1) | U-Boot 独立流程、TTL 救援文档模板 |
| [pbs05/ponwrt](https://github.com/pbs05/ponwrt) | target/image Makefile 写法、U-Boot 作为 package 的集成 |
| [pbs05/uboot-an758x](https://github.com/pbs05/uboot-an758x) | 光猫 U-Boot 补丁组织方式 |
| [pbs05/an758x-stock2ubi](https://github.com/pbs05/an758x-stock2ubi) | 原厂固件 → UBI 重打包 / 安装器 / 校准数据保留 |
| [u-boot/u-boot](https://github.com/u-boot/u-boot) | 原生 `bcm96855_defconfig` + `bcm6855.dtsi`（2022-08 Broadcom 上游化） |

> 这些项目是 Airoha / Realtek 平台，**驱动代码无法复用**，复用的是工程方法与流程。

## 免责声明

仅用于自有设备的合法研究、备份与互操作。刷机有变砖风险：本机虽有 A/B 双槽，但 **loader 只有一份**，改动引导程序前必须保留 `mtd1` 原始镜像并备好 TTL 救援。

## License

GPL-2.0（与 OpenWrt 一致）
