# BCM6855 XRDP / Runner 6.18 适配计划

> 2027-01-01 更新：实验分支已通过 [CFE2 单口收发](CFE2-LAN.md) 实测。
> 下文保留早期方案与硬件调查；请勿同时加载两个驱动。

> 日期：2026-12-27
> 分支：`6.18`（主线 6.18.60，OpenWrt pin `5fb9d9c`）
> 参考：crysister 的 `bcm685xx-immortalwrt` / `bcm685xx-packages`，规范见
> [`CRYSISTER-STYLE.md`](CRYSISTER-STYLE.md)

## 1. 为什么换路线

6.18 分支在 2026-11-14 冻结：`bcm_enet`（厂商 SDK impl7 + compat）依赖闭源
`rdpa.ko` 的运行时表，纯寄存器回放即使 6 核微码 + SRAM + 寄存器全量对齐，
Runner 也不往 CPU ring 投递（`drop_counter=0`，见
`docs/evidence/2026-11-13-ring-descriptor-format.md`）。

crysister 在 BCM6856 上的做法证明另一条路可行：
**绕开 rdpa，写纯源码 XRDP host-channel 驱动 + 自己的 host-bridge 微码**。
`bcm6856_xrdp` 直接管理 UNIMAC / MDIO / BBH ring / SBPM / FPM，
不依赖任何 Broadcom 闭源模块。

## 2. 硬件对照（实测/头文件）

| 块 | BCM6855（HG3142F） | BCM6856（作者） |
|---|---|---|
| XRDP 窗口 | `0x82000000` +16 MiB | `0x82d00000` 起 |
| RNR_MEM / INST / CNTXT | `0x82700000` / `+0x10000` / `+0x18000`，6 核×`0x20000` | `0x82c00000` / `+0x10000` / `+0x18000`，8 核×`0x20000` |
| RNR_REGS | `0x82800000`，6×`0x1000` | `0x82d00000`，8×`0x1000` |
| CPU ring 描述符表 | `0x82703000`（16×16 B） | BBH 子块 |
| DSPTCHR | `0x82880000` | — |
| BBH_TX / BBH_RX | `0x82890000`（3×`0x2000`）/ `0x82898000`（×`0x400`） | XRDP+`0x90000` / +`0x54000` |
| UBUS_SLV / SBPM / DMA | `0x828a0000` / `0x828a1000` / `0x828a1800` | XRDP+`0x98080` / +`0x99000` |
| UNIMAC conf/mib/top | `0x828a8000` / stride `0x1000`、`0x400`、`0x400` | XRDP+`0xa0000` |
| EGPHY / SGMII | `0x828ba204` / `0x828ba280` | RDB `0x1E`/`0x1F` |
| FPM | `0x82a00000` | `0x82a00000` |
| QM / DQM | `0x82c00000` / `0x82c80034` | `0x82100000` / 同类 |
| XRDP RCQ 等 | `0x82d00000`（`RCQ_GENERAL_CONFIG`=`0x82d08500`） | `0x82d00000` |
| MDIO / GPIO | `0xff802060` / `0xff800500` | 同 |

来源：`port/sdk-bcm96855/sdk/shared/opensource/include/bcm963xx/6855_map_part.h`、
`docs/evidence/2026-11-13-ring-descriptor-format.md`、
`port/sdk-bcm96855/compat/rdp_probe.c`。

## 3. Runner ISA 结论

- 取 `runner_fw_0.c`（`fw_binary_0[]`，8192 字，big-endian），用作者的
  `rnr-asm.py disasm` 直接解：
  - 2830 条命中 `[PROVEN]`，2162 条 `[UNVERIFIED]`（57%）
  - `0x08000021` 等重复字、`and/or/bset` 序列解码合理
  - 未识别部分多数是同一操作码的其它寻址/子类型变体：
    opcode 42 = 264 已证 / 554 未证，opcode 2 = 144 / 131，
    opcode 14 = 0 / 658，opcode 15 = 0 / 218，opcode 3 = 0 / 187
    （opcode = 字的高 6 位）
- **判断**：6855 Runner 与 GEN4 (v41) 同源，但指令表不全。
  下一步要拿 `vrnr.bin` / `rdd_runner_labels.h` 与反汇编对照，补齐指令表。

## 4. 里程碑

| 阶段 | 内容 | 状态 |
|---|---|---|
| M0 | 规范落地：`files-6.18`/`patches-6.18` 布局、`bcm6855_xrdp` 骨架（只读块探测）、Kconfig/Makefile 补丁 | **已完成（2026-12-27 实机通过）** |
| M1 | 实机读块寄存器/版本，与 6856 驱动逐块对照；补 `DT_BINDINGS.md` | 已完成首轮（§5） |
| M2 | 补全 Runner ISA 表（以 `vrnr.bin` 校验），把 `rnr-asm.py` 移植进仓库 | 待做 |
| M3 | host-bridge 微码（6855 地址）+ XRDP RX/TX ring + SBPM/FPM；`eth1..` 出包 | 待做（最大缺口） |
| M4 | UNIMAC + EGPHY/SGMII + MDIO5（代码已在作者驱动中，可参考改写） | **EGPHY/MDIO 已完成**：QEGPHY 上电、RDB 校准、1G 自协商，lan1 link up（§7）；UNIMAC/netdev 待做 |
| M5 | 与 `bcm_pcie`/r8169 共存（2.5G 口走 PCIe，4 个 LAN 走 XRDP） | 待做 |

## 5. M0 实机结果（2026-12-27）

- CI：run `51974068831`（完整构建）success；run `51983550575`（module_only）success 导出
  `zImage-nodtb`（6,668,272 B）+ `bcm96855-mb4784w.dtb`（8,528 B）。
- 内核 `Image` 中确认包含驱动字符串 `BCM6855 XRDP` / `bcm6855_xrdp`。
- `bootfs1` FIT 用新工具 `tools/fit_rebuild_slim.py` 重建（只保留 atf/uboot/fdt_uboot/kernel/
  fdt_968552CREF_CM_XG + conf_uboot/conf_lx_968552CREF_CM_XG，删掉 38 个其它板 DTB/78 个配置）：
  9,802,344 B（9.35 MiB）< bootfs1 静态卷 11,173,888 B，sha256 `a2dc425a…`。
  > 原 `fit_rebuild.py` 保留全部 DTB 会得到 ~11.6 MB，超出 bootfs1 卷 11.17 MB。
- `rootfs1` 用 CI 产物 `root.squashfs` 3,322,838 B，sha256 `c09186c9…`。
- 两个卷写入后按长度 `dd | sha256sum` 回读一致；启动日志 `test_logs/6.18-xrdp-boot.log`。

启动后驱动正常 probe（只读，无异常/无 panic）：

```text
[ 0.703552] bcm6855_xrdp 82000000.xrdp: BCM6855 XRDP v0.1: window 0x82000000+0x1000000
RNR_MEM    @0x82700000 = 0x00000000    RNR_REGS   @0x82800000 = 0x0101f301
RNR_INST0  @0x82710000 = 0x0600800a    DSPTCHR    @0x82880000 = 0x00000101
RNR_CNTXT0 @0x82718000 = 0x4c000000    BBH_TX     @0x82890000 = 0x00000001
RNR_PRED   @0x8271c000 = 0x40740000    BBH_RX     @0x82898000 = 0x00381215
RNR_QUAD   @0x82808400 = 0x00000000    UBUS_MSTR  @0x8289c000 = 0x00000001
UBUS_SLV   @0x828a0000 = 0xdeadbeef    SBPM       @0x828a1000 = 0x81ffc000
DMA        @0x828a1800 = 0x00000004    PSRAM      @0x828a2800 = 0x02007fff
UNIMAC     @0x828a8000 = 0x00000000    EGPHY      @0x828ba204 = 0x00000000
SGMII      @0x828ba280 = 0x0000a017    TCAM       @0x82900000 = 0x45021500
HASH       @0x82920000 = 0x00000000    BAC_IF     @0x82940000 = 0x00000000
NATC       @0x82950000 = 0x10051500    FPM        @0x82a00000 = 0x00000000
QM         @0x82c00000 = 0x00000307    DQM        @0x82c80000 = 0xccccdddd
XRDP_REG   @0x82d00000 = 0xdeadbeaf
```

其他确认：`/proc/device-tree/xrdp@82000000` 存在且 status=okay；OpenWrt SNAPSHOT `r0-5fb9d9c`；
USB 串口模块、r8169、realtek、hwmon、nft/ppp 全部正常加载（内核与 rootfs 同为 CI 构建，无失配）；
U-Boot 启动日志里出现 `Chip ID: BCM68552C_A1` 与厂商 `XRDP Ethernet driver initialize`
（`bcmbca_xrdp_init: Restore HW configuration` / `xrdp_leds_init Port 0..3 configured`）。

## 6. M1 实机结果（2026-12-27，CI run 51987541350）

刷入 bootfs1 = `bootfs1-6.18.60-m1.fit`（9,803,768 B，sha256 `71bd4eb4…`，由
`fit_rebuild_slim.py` 从 CI `zImage-nodtb` 6,669,696 B + DTB 8,528 B 重建）。

只读探测结果（`test_logs/6.18-xrdp-m1-boot.log`）：

- **CPU ring 描述符表（0x82703000）**：16 项全 0 —— U-Boot 的 XRDP 初始化没有建立 host CPU ring。
- **RNR 6 核**：只有 Core 0 被 U-Boot 配置过：

  | core | gctl | gen | ddr | psram | pc |
  |---|---|---|---|---|---|
  | 0 | `0101f301` | `0043003d` | `00800000` | `00000820` | `000000f4` |
  | 1..5 | `0101f300` | `00430000` | 0 | 0 | `00001ffe`（空闲） |

  （Core 0 的值与之前从 U-Boot access log 记录到的写入一致：gen `0x0043003d`、
  ddr `0x00800000`、psram `0x00000820`。Runner 微码未由 U-Boot 装载。）
- **MDIO_V1（0xff802060）**：C22 读成功；PHY addr 1..4 均返回
  `id=0xae025371 bmsr=0x79c9`，addr 6 返回 `id=0x0143bff0 bmsr=0x0109`。
  - 4 个 EGPHY 的 id 相同（`0xae02:0x5371`）是正常（同型号），但 bmsr 也完全相同需确认
    是否 MDIO 地址字段/PHY 映射与预期一致（当前有线口在 lan1，理论上只有一个口 link up）。
- 驱动 probe 正常、无 panic；6.18 其余功能（r8169 eth0、rootfs、串口）照常。

## 7. M2 结果：EGPHY 上电/校准/1G 链路（2026-12-27）

纯源码驱动里按厂商 SDK（`compat/phy_drv_compat.c` / `phy_drv_6846_egphy.c`）
补齐了以下三步，并用 loadable 测试模块在现有 6.18 内核上反复验证：

1. **QEGPHY_CTRL（0x828ba20c）**：
   - PHY_RESET=1 → PLL 250MHz → 清 IDDQ_GLOBAL_PWR/IDDQ_BIAS → `PHY_PHYAD=1`
     （vendor DT 无 `base-addr`，默认 1；**写 2 会把四口 MDIO 地址整体移位，
     这是之前 4 个 PHY 读数完全一样、link 永远 down 的原因**）→ PLL 125MHz → 释放 reset。
   - 之前没做 QEGPHY_CTRL 初始化时 4 个口 BMCR/BMSR 都是同一组值且 link down。
2. **EGPHY 初始化**：BMCR reset → `0x04=0x01e1`、`0x09=0x0200` → 12 条 RDB AFE 校准
   （0x17=0x0f7e/0x15=0、0x1e/0x1f 写 RDB、0x87=0x8000 提交）→ AN restart。
3. **等 1G 自动协商**：AN 后最多轮询 ~4s（BMSR 连读两次取 latch-low 后的当前值）。

实测输出（测试模块 `bcm6855_xrdp_t.ko`，unbind 内置驱动后 insmod）：

```text
qegphy ctrl=0x00000522
egphy1 link=down bmsr=79c9 bmcr=1140 stat1000=0000
egphy2 link=up   bmsr=79ed bmcr=1140 stat1000=2800   <- lan1 有线口, 1000BASE-T full
egphy3 link=down bmsr=79c9 bmcr=1140 stat1000=0000
egphy4 link=down bmsr=79c9 bmcr=1140 stat1000=0000
```

> 快速迭代方法：在自己 Ubuntu 内核树里把同一份源码以不同驱动名
> （`BCM6855_XRDP_DRV_NAME="bcm6855_xrdp_t"`）编成 `.ko`（vermagic 相同），
> 串口用 `printf '\ooo'` 分块传上去，`unbind` 内置驱动 → `insmod` → `dmesg`。
> 一次迭代 1 分钟，不用等 CI（CI 全量 ~40 分钟）。

固化到内核后的验证（commit `5948d73`，CI run `52082255611`：
`bootfs1-6.18.60-m2d.fit` 9,806,792 B sha `47c1b29e…`，`test_logs/6.18-xrdp-m2d-boot.log`）：

```text
qegphy ctrl=0x00000120
egphy2 link=up bmsr=79ed bmcr=1140 stat1000=2800
egphy1/3/4 link=down
```

## 8. 约束

- 新驱动全部 `GPL-2.0-or-later` + SPDX，纯源码，`files-6.18` 下。
- 不修改 `vendor/` 与 bootfs 路径；先保证 6.18 能继续从 NAND 启动、2.5G 可用。
- 所有写寄存器实验走 `module_param` 开关，默认只读。
