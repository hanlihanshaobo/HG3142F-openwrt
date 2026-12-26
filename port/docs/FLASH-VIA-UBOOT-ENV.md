# 6.18 下的远程刷写与 U-Boot env 操作记录（2026-12-27）

设备跑 6.18 时没有 `/proc/nvram/set`、没有 LAN1 驱动、没有网络（只有 2.5G 口的
eth0）。要重新进 recovery 刷机，需要从 6.18 Linux 直接改 U-Boot env。

## U-Boot env 存储

- 主 env：mtd0（loader 分区）偏移 `0x40000`，块 2（128 KiB 擦除块）
- 备份 env：mtd0 偏移 `0xb1000`（块 5 内）
- 格式（见 `tools/env_crc.py`）：

  ```
  +0x00  "vnEu"（4B）
  +0x04  len   u32 LE = 0x4000
  +0x08  crc32 u32 LE = zlib.crc32(payload[0:0x3ffc])
  +0x0c  payload 0x4000 B（KEY=VALUE\0... 之后 0xFF 填充）
  ```

本次操作前主 env CRC 不匹配（U-Boot 回退到 0xb1000 备份 env）。
写入一份 CRC 正确的主 env（`once=run rz_rec`）后，U-Boot 改用主 env。

## 从 6.18 改主 env 的步骤

```sh
# 1) 读整块（保留 0x45000 等其它数据）
nanddump -s 0x40000 -l 0x20000 -f /tmp/b2.bin /dev/mtd0
cp /tmp/b2.bin /root/b2_orig.bin          # 备份到 overlay（持久）

# 2) 用新 env（16396 B）替换块的前 16 KiB（PC 侧生成，printf 八进制串口传入）
dd if=/tmp/env_new.bin of=/tmp/b2.bin bs=16396 count=1 conv=notrunc
sha256sum /tmp/b2.bin

# 3) 写回块 2
flash_erase /dev/mtd0 0x40000 1           # 注意：start 参数是字节偏移！
nandwrite -p -s 0x40000 /dev/mtd0 /tmp/b2.bin

# 4) 回读校验
nanddump -s 0x40000 -l 0x20000 -f /tmp/b2chk.bin /dev/mtd0
sha256sum /tmp/b2chk.bin /tmp/b2.bin      # 必须一致
reboot -f                                 # once=run rz_rec → 进 recovery
```

> 坑：`flash_erase /dev/mtd0 2 1` 里的 `2` 是**字节偏移**不是块号，会擦掉块 0
> （loader 的 SPL，`0x0..0x1ffff`）。实测中已发生并用本机
> `firmware_backup/HG3142F_SN071604000686503_20261028/mtd0_fullflash.bin`
> 前 128 KiB 恢复（`sha256 fa866838…`），`flash_erase /dev/mtd0 0 1` +
> `nandwrite -p -s 0 /dev/mtd0 /tmp/b0.bin`。

## recovery 里刷机

recovery initramfs（4.19，`rz_rec` 进入）有 `nc`、`ubiupdatevol`、`/proc/nvram/set`，
网络走 LAN1（`br-lan 192.168.1.1`，PC `192.168.1.113`）：

```sh
# PC 起 raw server（端口自定）；设备：
cd /tmp; nc 192.168.1.113 9013 < /dev/null > b.fit
sha256sum b.fit
ubiupdatevol /dev/ubi0_3 /tmp/b.fit       # bootfs1；(rootfs1 = ubi0_4)
dd if=/dev/ubi0_3 bs=<size> count=1 2>/dev/null | sha256sum

echo 'once=run rz_img1' > /proc/nvram/set; sync
reboot -f
```

recovery 里 `/proc/nvram/set` 会更新主 env（`/proc/environment/once` 可见）。
