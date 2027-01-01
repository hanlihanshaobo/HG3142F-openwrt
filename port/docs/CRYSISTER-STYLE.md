# crysister/bcm685xx 参考规范与 6.18 适配约定

> 参考仓库（原链接 `github.com/crysister/bcm685xx` 已改名为下列仓库）：
>
> | 仓库 | 作用 |
> |---|---|
> | [`crysister/bcm685xx-immortalwrt`](https://github.com/crysister/bcm685xx-immortalwrt) | ImmortalWrt 6.18 树：`target/linux/bcmbca`（DTS、`files-6.18` 纯源码驱动、`patches-6.18`、`base-files`、`image/Makefile`、`config-6.18`）+ `configs/bcm685xx.config` |
> | [`crysister/bcm685xx-packages`](https://github.com/crysister/bcm685xx-packages) | 独立 feed：`kmod-*` 内核模块 + LuCI 应用（`bcm6856-sys` / `rnr-offload` / `pon` / `fxs` / `toys` …） |
> | [`crysister/bcm685xx-uboot`](https://github.com/crysister/bcm685xx-uboot) | U-Boot：启动 XRDP Core 0 / 加载 host-bridge 微码 |
> | `crysister/bcm685xx-factory`、`bcm685xx-migration-tools` | 出厂数据 / 迁移工具（Rust） |
>
> 作者平台：**BCM6856 / BCM68560（ARM64 Cortex-A53，8 核 Runner GEN4 v41）**，设备天邑 TEWA-1108V。
> 我们用其中的**规范与方法**，硬件寄存器不能照抄（我们是 BCM6855x / bcm96855，ARMv7 Cortex-A7，6 核 Runner）。

## 一、代码规范（从作者仓库提炼，6.18 分支新代码必须遵守）

1. **许可证 / SPDX**
   - 所有新文件第一行必须是 SPDX 头：
     - C / H / Kconfig / Makefile / 脚本：`SPDX-License-Identifier: GPL-2.0-or-later`
       （C 用 `// SPDX-License-Identifier: GPL-2.0-or-later` 或 `/* SPDX-... */`）
     - DTS / DTSI：`// SPDX-License-Identifier: GPL-2.0-or-later OR MIT`
   - 仓库 `LICENSE` 用 GPL-2.0-or-later 原文。
2. **纯源码（zero-blob）**
   - 驱动一律纯源码放进 `target/linux/bcmbca/files-6.18/<内核相对路径>/`，
     通过 `patches-6.18/NNN-<描述>.patch` 挂到内核 `Kconfig` / `Makefile`。
   - 不再新增依赖厂商 SDK 二进制或 out-of-tree `port/sdk-*` 的“补丁式”驱动。
     老的 `port/sdk-bcm96855` 只在归档/兼容范围内保留。
3. **目录布局**（`port/overlay/target/linux/bcmbca/` 对齐到 OpenWrt 标准）
   ```text
   target/linux/bcmbca/
   ├── Makefile                  # 已有
   ├── config-6.18               # 内核配置片段（含 CONFIG_BCM6855_XRDP=y）
   ├── dts/                      # bcm96855-mb4784w.dts
   ├── files-6.18/
   │   └── drivers/net/ethernet/broadcom/bcm6855_xrdp/
   │       ├── Kconfig
   │       ├── Makefile
   │       ├── bcm6855_xrdp_main.c
   │       ├── bcm6855_xrdp.h
   │       └── DT_BINDINGS.md
   ├── patches-6.18/
   │   └── 700-net-ethernet-broadcom-add-bcm6855-xrdp.patch
   ├── base-files/               # board.d / uci-defaults（已有）
   ├── generic/target.mk         # 已有
   └── image/Makefile            # 已有
   ```
4. **命名**
   - 驱动名：`bcm6855_<block>`（对应作者的 `bcm6856_xrdp`、`bcm6856_sbpm`）。
   - 文件拆分：`<drv>_main.c`（platform/netdev）、`<drv>_mdio.c`、`<drv>_sbpm.c`、`<drv>_serdes.c`、`<drv>_debug.c`。
   - 每个驱动带一份 `DT_BINDINGS.md`（节点、reg-names、端口子节点）。
5. **内核代码风格**
   - 标准 Linux 内核风格（tab 缩进、`/* */` 注释、`pr_info` 带驱动前缀）。
   - 硬件地址集中放 `<drv>.h`，用 `BCM6855_...` 前缀，注释写清来源（SDK 头 / 文档 / 实测）。
   - 默认不写硬件；探测类代码必须 `module_param` 开关、只读寄存器。
6. **提交信息**
   - `<子域>: <驱动/模块>: <一句话>`，例如：
     - `bcmbca: bcm6855_xrdp: add pure-source XRDP skeleton`
     - `bcmbca: bcm6855_xrdp: probe XRDP block map`
   - 正文写清：依据、范围、未验证项。
7. **文档**
   - 移植计划 / 实验证据放 `port/docs/` 与 `docs/evidence/`，文件名带日期。
   - 每个结论给可复现命令或日志路径；未验证的明确标注“待实机”。
8. **UI/包**
   - LuCI 包放独立目录（`package/` 或 feeds），`PKG_LICENSE:=GPL-2.0-or-later`，
     JS/CSS 用 `.bcm-*` 命名空间，双语文案用 `zh_Hans`。

## 二、作者 XRDP 方案要点（可直接借鉴的思路）

- `bcm6856_xrdp`（in-tree, ~130 KB C）：不依赖 `rdpa.ko`，直接驱动
  **XRDP host channel**：
  - UNIMAC（`XRDP + 0xa0000`，stride 0x1000）、MIB（`+0xa8000`）、TOP（`+0xaa000`）
  - MDIO5 控制器（`0xff802060`）、EGPHY RDB、YT8821 2.5G PHY
  - BBH RX ring（64×16 B）、Host TX ring（64×16 B）、SBPM 缓冲池（128 B block，`BN` 句柄）
  - FPM（`0x82a00000`）DDR 缓冲池、中断 + NAPI + hrtimer
- **Runner 微码**：作者写了 clean-room 的 GEN4 (v41) 汇编器 `rnr-asm.py` +
  `rnr_host_bridge.S`（Core 0 host-bridge：vec_boot / vec_trap / rx_entry / tx_entry），
  由 U-Boot 2026.07（`bcm685xx_xrdp_log.h`）加载并启动 XRDP Core 0，
  Linux 驱动默认直接 attach（可选 `load_rnr_fw=1` 由 `request_firmware()` 加载）。
- 结论：**在 6.18 上跑 LAN，不需要闭源 rdpa.ko；需要的是**
  ① 纯源码 XRDP host-channel 驱动；② 能启动/喂 Runner Core 的 host-bridge 微码。

## 三、BCM6855（HG3142F）与 BCM6856 的差异（硬件事实）

来源：`port/sdk-bcm96855/sdk/shared/opensource/include/bcm963xx/6855_map_part.h`、
`docs/evidence/2026-11-13-ring-descriptor-format.md`、
`port/sdk-bcm96855/compat/rdp_probe.c`。

| 块 | BCM6855（本机） | BCM6856（作者） |
|---|---|---|
| XRDP 总窗口 | `0x82000000`，16 MiB | `0x82d00000` 起 |
| Runner 内存/指令/上下文 | `0x82700000`（6 核，步长 `0x20000`；inst +`0x10000`，cntxt +`0x18000`） | `0x82c00000`（8 核；inst +`0x10000`，cntxt +`0x18000`） |
| Runner 寄存器块 | `0x82800000`（6×`0x1000`） | `0x82d00000`（8×`0x1000`） |
| CPU ring 描述符表 | `0x82703000`（16×16 B；ring3/ring4 在用） | BBH 子块内 |
| DSPTCHR | `0x82880000` | — |
| BBH_TX | `0x82890000`（3 实例×`0x2000`） | XRDP+`0x90000` |
| BBH_RX | `0x82898000`（端口×`0x400`） | XRDP+`0x54000` |
| UBUS_SLV / SBPM / DMA | `0x828a0000` / `0x828a1000` / `0x828a1800` | XRDP+`0x98080` / +`0x99000` |
| UNIMAC | `0x828a8000`（conf `0x1000`、mib/top `0x400`） | XRDP+`0xa0000` |
| EGPHY / SGMII | `0x828ba204` / `0x828ba280` | RDB 编码 `0x1E`/`0x1F`（同类） |
| FPM | `0x82a00000` | `0x82a00000`（相同） |
| QM / DQM | `0x82c00000` / `0x82c80034` | `0x82100000` / 同类 |
| TCAM / HASH / NATC | `0x82900000` / `0x82920000` / `0x82950000` | 同类 |
| XRDP 寄存器（RCQ 等） | `0x82d00000`（RCQ 通用配置 `0x82d08500`） | `0x82d00000` |
| MDIO | `0xff802060` | `0xff802060` |
| GPIO | `0xff800500` | `0xff800500` |

**Runner ISA 兼容性（2026-12-27 实测分析）**：
用作者的 `rnr-asm.py disasm` 直接反汇编 6855 厂商标 `runner_fw_0.c`（8192 字，BE）：
`2830 PROVEN / 2162 UNVERIFIED`（~57% 指令被其已证指令集识别），
操作数格式（rA/rB/立即数）解出的 `and/or/add/bset` 序列合理；
未识别部分多数落在同一操作码的其它寻址/子类型变体上（如 opcode 42：264 已证 / 554 未证）。
→ **6855 的 Runner 与 GEN4 (v41) 高度同源**，但需补全指令表才能写 6855 的微码。
（证据脚本：`tools/rnr_isa_probe.py`，见 `port/docs/XRDP-6855-PLAN.md`。）

## 四、6.18 分支落地步骤

见 [`XRDP-6855-PLAN.md`](XRDP-6855-PLAN.md)。
