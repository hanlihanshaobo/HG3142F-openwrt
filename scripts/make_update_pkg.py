# -*- coding: utf-8 -*-
"""把 bootfs.fit + rootfs.squashfs 打成一个升级包（单文件，类 sysupgrade）。

包格式（小端）：
  +0x00  magic   "HGUP"
  +0x04  version u32 = 1
  +0x08  slot    u32  (1 或 2)
  +0x0c  count   u32  (1 或 2)
  +0x10  reserved 16 字节 0
  +0x20  段表，每段 48 字节：
         vol_id  u32
         offset  u32   （从文件头算起）
         size    u32
         flags   u32   （保留，0）
         sha256  32 字节
  数据区按 4 字节对齐

用法：
  python tools/make_update_pkg.py --slot 1 --bootfs bootfs.fit --rootfs root.squashfs -o update.pkg
  python tools/make_update_pkg.py --slot 1 --rootfs root.squashfs -o rootonly.pkg
"""
import argparse
import hashlib
import struct

MAGIC = b'HGUP'
VERSION = 1
HDR = 32
SEC = 48

VOLS = {
    1: {'bootfs': 3, 'rootfs': 4},
    2: {'bootfs': 5, 'rootfs': 6},
}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--slot', type=int, choices=[1, 2], required=True)
    ap.add_argument('--bootfs')
    ap.add_argument('--rootfs')
    ap.add_argument('-o', '--out', required=True)
    a = ap.parse_args()

    parts = []
    if a.bootfs:
        parts.append(('bootfs', open(a.bootfs, 'rb').read()))
    if a.rootfs:
        parts.append(('rootfs', open(a.rootfs, 'rb').read()))
    if not parts:
        raise SystemExit('至少给 --bootfs 或 --rootfs')

    off = HDR + SEC * len(parts)
    off = (off + 3) & ~3
    entries = []
    blobs = []
    for kind, data in parts:
        vol = VOLS[a.slot][kind]
        entries.append((vol, off, len(data), hashlib.sha256(data).digest()))
        blobs.append(data)
        off = (off + len(data) + 3) & ~3

    out = bytearray()
    out += MAGIC + struct.pack('<III', VERSION, a.slot, len(parts))
    out += b'\x00' * 16
    for vol, o, size, sha in entries:
        out += struct.pack('<IIII', vol, o, size, 0) + sha
    while len(out) < off:
        # 段表后、数据前的对齐填充
        if len(out) >= HDR + SEC * len(parts):
            break
        out += b'\x00'
    out += b'\x00' * (HDR + SEC * len(parts) - len(out))
    while len(out) % 4:
        out += b'\x00'
    for data in blobs:
        out += data
        while len(out) % 4:
            out += b'\x00'

    open(a.out, 'wb').write(bytes(out))
    print('写出 %s：%d 字节 (%.2f MB), slot=%d' % (a.out, len(out), len(out) / 1048576.0, a.slot))
    for (vol, o, size, sha), (kind, _) in zip(entries, parts):
        print('  %-6s vol=%d off=%#x size=%d sha256=%s' % (kind, vol, o, size, sha.hex()[:32] + '…'))


if __name__ == '__main__':
    main()
