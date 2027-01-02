<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# 烽火 HG3142F · BCM68552C_A1 · bcmbca/armv7

BCM68552 采用 32 位 Cortex-A7，使用 `bcmbca/armv7`。原厂 U-Boot 留下 BCM6855
XRDP_CFE2 程序，Linux 的 [CFE2 驱动](files-6.18/drivers/net/ethernet/broadcom/bcm6855_cfe2)
接管 UNIMAC、CPU SRAM FIFO、PSRAM 多块报文、SBPM 缓冲链和 BBH TX。
源码不包含 Runner 微码，不加载 BCM6856/6858 的驱动和固件。

## 构建和使用

按 [BCM685xx 编译指南](../../../README.bcm685xx.zh-CN.md#快速编译指南) 更新 feeds 后执行：

```sh
cp configs/fiberhome-hg3142f.config .config
make defconfig
make -j$(nproc)
```

[GitHub Actions](https://github.com/hanlihanshaobo/HG3142F-openwrt/actions/workflows/build-openwrt.yml)
选择 `fiberhome-hg3142f`。CI 额外核对内核符号、FIT、[设备树](dts/bcm6855-fiberhome-hg3142f.dts)
及内嵌的文件清单。`feeds.buildinfo` 记录本次实际使用的软件源版本。

产物 `bin/targets/bcmbca/armv7/*-fiberhome_hg3142f-initramfs-recovery.itb`
包含内置 Zstd initramfs 的 zImage 和禁用 NAND 的 DTB，加载及入口地址均为 `0x01000000`。
仅用 U-Boot `bootm` 启动该 FIT，
禁止覆盖 bootfs 或用 sysupgrade 刷写。配置和密码随重启重置。默认镜像在 LAN 启动前
生成随机 root 密码，在串口执行 `cat /tmp/hg618-password` 可查看本次密码。
`board.d/02_network` 将 `eth0` 加入 `br-lan`，管理地址 `192.168.1.1/24`。
单口管理镜像不提供 WAN，DHCP 不下发默认网关和 DNS。
先通过内存启动验证，保留原厂槽、恢复系统及已验证的旧 FIT。每次构建都要重新核对
文件长度和校验值。不要使用 U-Boot `ubi write` 或 6.18 裸写 NAND。

## 当前源码的验证要点

原厂 4.19 能通过 PSCI v1.1 启动三核，其 DTB 为低地址预留了 `0x108000` 字节。
`713` 补丁把解压目的地址移到 `0x00108000`，LPAE 初始页表位于 `0x00103000`，
避开原厂监控固件。内核通过 PSCI 启动从核并处理重启，BCM7038 负责看门狗。
这些改动需要在新镜像上分别检查，不能用下方旧版实测推断。

接一条千兆网线，保持原厂 U-Boot 初始化的硬件状态，启动后在串口检查：

```sh
cat /sys/devices/system/cpu/online
ifstatus lan
ethtool -i eth0
ethtool eth0
ethtool -S eth0
ip -s link show eth0
ubus call system watchdog
```

内置平台驱动检查 `brcm,bcm6855` 和启用的 `brcm,bcm6855-cfe2`
节点（`reg = <0x82000000 0x008ac000>`）、指令区 CRC32 `350fd58d`、
9 项上下文、Runner/调度状态和 4 个 UNIMAC 的初始命令。仅当一个 GPHY
处于 1000/full 且 BBH RX 已启用时才开启收发。驱动每秒检查一次链路，
绑定后只接受同一个物理口，断链或多口协商时暂停。`mac_port` 的 0–3 对应
硬件 MAC 编号，4 表示尚未绑定。若 `datapath_failed` 为 1，应保留日志并重启。
驱动优先读取设备树中的 MAC；引导器未传入有效地址时使用随机地址。

预设选用 Argon、中文 LuCI、`luci-app-bcm685xx-client-stats`、BBR、CAKE、
WireGuard 内核模块以及 `ethtool`、`iperf3` 等工具。客户端统计读取 Linux
conntrack；没有启用 NATC 硬件加速、PON、超频或光模块控制。

## CI 120

[GitHub Actions #120](https://github.com/hanlihanshaobo/HG3142F-openwrt/actions/runs/53224654415)
构建的 ImmortalWrt SNAPSHOT `r0-b4da1e2`，Linux 6.18.64，目标 `bcmbca/armv7`。
实测使用原始 `immortalwrt-bcmbca-armv7-fiberhome_hg3142f-initramfs-recovery.itb`，
7,495,828 字节，SHA256 `409ca54c755c009e3238605a0f503f2146db8a184e4af9ec795831687cf6b70e`。

1. U-Boot 通过 `loadx` 接收 FIT，在内存中试启动。内核和设备树均通过 CRC32 与 SHA1 校验。
2. 返回 4.19 恢复系统后，在已备份的 `rootfs_data` 根目录新增独立文件。测试机沿用预留路径
   `/ow118.itb` 存放 #120，保留 `/ow618.itb` 中的 #117。文件名由测试机的引导配置决定。
   只读重挂后 SHA256 匹配，U-Boot `ubifsload` 读回整包 CRC32 为 `8ba45a82`。
   两个固件槽、恢复卷及诊断卷的摘要均未变，ECC 错误与纠正位均为 0。
3. 通过 4.19 厂商接口切换 `once`，保留 `bootcmd` 和 RESET 恢复入口。首次文件引导、
   普通 `reboot`、断电再上电均成功。三次均注册 `cfe0`（MAC1，1000/full），
   DHCP、SSH 指纹核对和登录、LuCI 登录和概览页、`fw4 check`、硬件看门狗均通过。
   根文件系统为 tmpfs，重启后测试文件消失，SSH 主机密钥、密码和 MAC 会重新生成。

### 单网口直连实测

冷启动后，用 iperf3 每方向单独测试 10 秒，表中为接收端速率。网线始终连接同一端口。

| 测试 | 电脑 → HG3142F | HG3142F → 电脑 |
|---|---:|---:|
| TCP | 433.307 Mbit/s | 414.466 Mbit/s |
| UDP，目标 100 Mbit/s，载荷 1400 字节 | 99.807 Mbit/s | 100.023 Mbit/s |
| UDP 丢包 | 135/89286（0.1512%） | 0/89312 |

默认缓冲区下，电脑到光猫的两轮 UDP 分别丢 135 和 58 个包，光猫端 `RcvbufErrors`
增量分别为 135 和 58。交替使用 `iperf3 -w 1M` 的两轮均未观察到丢包，系统默认值未改。
八种长度的 ICMP 回显通过 2047/2048，1 次超时，收到的载荷逐字节一致，中位延迟 0.930 ms。
主测试期间 `cfe0` 的 RX dropped 从 14 增至 21，收发错误和 MAC1 FCS 错误均为 0。

`possible` 和 `present` 为 `0-2`，`online` 仅为 `0`，`CONFIG_ARM_PSCI` 未启用。
上述结果仅覆盖单口短时直连；尚未验证长时间运行、其他 CPU 核心或 PON。
驱动使用 500 µs 定时器调度 NAPI，不支持热插拔、硬件交换、多口并发或 SGMII。

## 历史实机依据（OpenWrt 6.18.60）

- [公开参考实现](https://github.com/RMerl/asuswrt-merlin.ng/tree/cd17e2a2cc4a1591a86146800350f92671cfb50d/release/src-rt-5.04axhnd.675x/bootloaders/u-boot-2019.07/drivers/net/bcmbca/xrdp)：
  `data_path_6855.c` 编码后的 1281 对初始化数据和结束项与本机 U-Boot 相同；
  `bcmbca_xrdp_api.c` 与 GEN45 的 `rdd_data_structures.h` 将 TX 块数放在 word1 的 bit[20:14]。
- 只打开 MAC2 接收 600 ms，5 个广播帧对应 5 份 RX 描述符，PSRAM 还原的帧长
  74/82/90/98/106 B，UDP 校验和和载荷一致。启用驱动后 FIFO 清空。
- 在 MAC2 和 MAC3 分别实测 2048 次 ICMP 回显，核对每个字节。载荷：
  32/68/69/86/87/256/1024/1472 B。MAC3 `down/up` 恢复命令并重新启用。
  这些测试使用独立编译的同源码 `.ko` 和诊断 initramfs。

### 完整 OpenWrt 镜像实测

[Actions #117](https://github.com/hanlihanshaobo/HG3142F-openwrt/actions/runs/53170412059)
的 `hg3142f-cfe2-full.itb` 由 4.19 恢复系统保存到 `rootfs_data` 卷根目录，
经 U-Boot `ubifsload` 读回并校验。首次启动、`reboot` 和断电冷启动均注册 MAC1
1000/full，DHCP、LuCI 登录、SSH 和 `fw4 check` 通过。Linux 6.18 禁用 NAND。

iperf3 单向各 10 秒，TCP 接收端速率为电脑到光猫 446.6 Mbit/s，反向 409.2 Mbit/s。
100 Mbit/s UDP 丢包率分别为 0.357% 和 0%。冷启动后多尺寸 ICMP 通过 2047/2048。
实测仅 CPU0 在线，`CONFIG_ARM_PSCI` 未启用。
