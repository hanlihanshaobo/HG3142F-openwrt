# HG3142F 单口以太网实验（BCM68552C_A1，Linux 6.18.60）

`kmod-hg-cfe2` 使用 U-Boot 留下的 BCM6855 XRDP_CFE2 程序和已协商的 GPHY。
Linux 模块处理 UNIMAC、CPU SRAM FIFO、PSRAM 多块报文、SBPM 缓冲链和 BBH TX。
本仓库的模块不分发或重写 Runner 微码，也不需要运行 4.19 的 RDPA 模块。

## 构建和使用

`port/scripts/prepare.sh` 将 `port/overlay/package/kernel/hg-cfe2` 叠加到 OpenWrt。
主分支在 `port/configs/mb4784w.config` 选用 `CONFIG_PACKAGE_kmod-hg-cfe2=y`，
关掉 `CONFIG_BCM6855_XRDP`，以免旧 PHY 探测驱动先修改硬件。`S17cfe2` 自动加载模块。
GitHub Actions 的完整构建导出 `hg3142f-cfe2-full.itb`，含内置 OpenWrt
initramfs 的 zImage 和禁用 NAND 的 DTB。仅用 U-Boot `bootm` 启动该 FIT，
禁止覆盖 bootfs 或用 sysupgrade 刷写。配置和密码随重启重置。默认空密码时，
串口执行 `cat /tmp/hg618-password` 获取本次启动的随机 root 密码。
`br-lan` 使用 `cfe0`，管理地址 `192.168.1.1/24`，DHCP 不下发网关和 DNS。
在已经准备好 6.18.60 工具链、内核和目标配置的 OpenWrt 源码目录运行：

```sh
make package/kernel/hg-cfe2/compile V=s
```

仅在原厂 U-Boot 启动的 HG3142F 上使用，接一条直连千兆网线。
确认未运行 `bcm_enet`、`bcm6855_xrdp`、RDPA 或其他访问同一硬件的驱动。
链路协商完成后，在测试系统串口检查（首次加载失败时可重试）：

```sh
/etc/init.d/cfe2 start
ifstatus lan
ip link show cfe0
cat /proc/net/dev
```

模块仅在以下条件满足时注册：匹配板型、指令区 CRC32 `350fd58d`、
9 项上下文和 Runner/调度状态，4 个 UNIMAC 初始命令均为 `018000d8`，
仅 1 个 GPHY 处于 1000/full 且 BBH RX 已启用。未完成协商时可稍后再加载。
关闭接口会恢复 UNIMAC 命令。SBPM 应答或描述符异常时驱动停止收发；
此时应记录控制台日志并重启，不能假定缓冲链已全部回收。

## 实机依据

- [公开参考实现](https://github.com/RMerl/asuswrt-merlin.ng/tree/cd17e2a2cc4a1591a86146800350f92671cfb50d/release/src-rt-5.04axhnd.675x/bootloaders/u-boot-2019.07/drivers/net/bcmbca/xrdp)：
  `data_path_6855.c` 编码后的 1281 对初始化数据和结束项与本机 U-Boot 相同；
  `bcmbca_xrdp_api.c` 与 GEN45 的 `rdd_data_structures.h` 将 TX 块数放在 word1 的 bit[20:14]。
- 只打开 MAC2 接收 600 ms，5 个广播帧对应 5 份 RX 描述符，PSRAM 还原的帧长
  74/82/90/98/106 B，UDP 校验和和载荷一致。启用驱动后 FIFO 清空。
- 在 MAC2 和 MAC3 分别实测 2048 次 ICMP 回显，核对每个字节。载荷：
  32/68/69/86/87/256/1024/1472 B。MAC3 `down/up` 恢复命令并重新启用。
  这些测试使用独立编译的同源码 `.ko` 和诊断 initramfs。

## 完整 OpenWrt 镜像实测

[Actions #117](https://github.com/hanlihanshaobo/HG3142F-openwrt/actions/runs/53170412059)
的 `hg3142f-cfe2-full.itb` 由 4.19 恢复系统保存到 `rootfs_data` 卷根目录，
经 U-Boot `ubifsload` 读回并校验。首次启动、`reboot` 和断电冷启动均注册 MAC1
1000/full，DHCP、LuCI 登录、SSH 和 `fw4 check` 通过。Linux 6.18 禁用 NAND。

iperf3 单向各 10 秒，TCP 接收端速率为电脑到光猫 446.6 Mbit/s，反向 409.2 Mbit/s。
100 Mbit/s UDP 丢包率分别为 0.357% 和 0%。冷启动后多尺寸 ICMP 通过 2047/2048。
实测仅 CPU0 在线，`CONFIG_ARM_PSCI` 未启用。

驱动用 500 µs 定时器调度 NAPI，使用随机 MAC，不支持热插拔、硬件交换、
多口并发、SGMII 或 PON。链路协商速率不代表吞吐。
