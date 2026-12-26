# BCM6855 XRDP / Runner 6.18 适配计划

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
| M0 | 规范落地：`files-6.18`/`patches-6.18` 布局、`bcm6855_xrdp` 骨架（只读块探测）、Kconfig/Makefile 补丁 | **本次提交** |
| M1 | 实机读块寄存器/版本，与 6856 驱动逐块对照；补 `DT_BINDINGS.md` | 待实机 |
| M2 | 补全 Runner ISA 表（以 `vrnr.bin` 校验），把 `rnr-asm.py` 移植进仓库 | 待做 |
| M3 | host-bridge 微码（6855 地址）+ XRDP RX/TX ring + SBPM/FPM；`eth1..` 出包 | 待做 |
| M4 | UNIMAC + EGPHY/SGMII + MDIO5（代码已在作者驱动中，可参考改写） | 待做 |
| M5 | 与 `bcm_pcie`/r8169 共存（2.5G 口走 PCIe，4 个 LAN 走 XRDP） | 待做 |

## 5. 约束

- 新驱动全部 `GPL-2.0-or-later` + SPDX，纯源码，`files-6.18` 下。
- 不修改 `vendor/` 与 bootfs 路径；先保证 6.18 能继续从 NAND 启动、2.5G 可用。
- 所有写寄存器实验走 `module_param` 开关，默认只读。
