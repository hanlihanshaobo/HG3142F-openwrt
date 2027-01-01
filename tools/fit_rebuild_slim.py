#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
fit_rebuild_slim.py —— 精简版 FIT 重建：只保留本板所需的子镜像与配置。

背景：
  CI 的 zImage-nodtb 约 6.67 MB，比厂商 4.19 kernel（6.1 MB）大 0.5 MB；
  直接替换进原厂 FIT（11.08 MB）会超出 bootfs1 静态卷（11,173,888 B）。

做法：
  保留 /images: atf, uboot, fdt_uboot, kernel, fdt_<boardid>
  保留 /configurations: conf_uboot, conf_lx_<boardid>（并设为 default）
  其余 39 个板级 DTB / 配置全部删掉，释放 ~1.8 MB。

用法：
  python tools/fit_rebuild_slim.py <原厂.fit> <zImage> <dtb> <输出.fit> [boardid]
"""
import hashlib
import struct
import sys

sys.path.insert(0, 'tools')
import fit_rebuild  # noqa: E402
from fit_patch import Fit, digest  # noqa: E402

FDT_MAGIC = 0xD00DFEED
T_BEGIN, T_END_NODE, T_PROP, T_END = 1, 2, 3, 9
RSV_SIZE = 16          # 最小 mem_rsvmap
HDR_SIZE = 40


def set_prop(node, name, value):
    node.props[name.encode()] = (0, len(value), bytearray(value))


def main():
    if len(sys.argv) < 5:
        print(__doc__)
        sys.exit(1)
    src, kimg, dtb, dst = sys.argv[1:5]
    boardid = sys.argv[5] if len(sys.argv) > 5 else '968552CREF_CM_XG'

    f = Fit(src)
    fdt_name = 'fdt_%s' % boardid
    keep_images = {'atf', 'uboot', 'fdt_uboot', 'kernel', fdt_name}
    keep_configs = {'conf_uboot', 'conf_lx_%s' % boardid}

    images_node = f.images_node()
    dropped = [n for n in images_node.children if n.name not in keep_images]
    images_node.children = [n for n in images_node.children if n.name in keep_images]
    print('丢弃 images: %d 个' % len(dropped))

    cfg = None
    for c in f.root.children:
        if c.name == 'configurations':
            cfg = c
            break
    if cfg is None:
        print('无 configurations 节点')
        sys.exit(2)
    dropped_cfg = [n for n in cfg.children if n.name not in keep_configs]
    cfg.children = [n for n in cfg.children if n.name in keep_configs]
    set_prop(cfg, 'default', ('conf_lx_%s' % boardid).encode() + b'\x00')
    print('丢弃 configurations: %d 个' % len(dropped_cfg))

    for n in ('atf', 'uboot', 'kernel', fdt_name):
        if f.image(n) is None:
            print('缺少节点 /images/%s' % n)
            sys.exit(2)

    old_ksize = f.img_size('kernel')
    old_fsize = f.img_size(fdt_name)

    kn = f.image('kernel')
    set_prop(kn, 'compression', b'none\x00')
    set_prop(kn, 'load', struct.pack('>I', 0x01000000))
    set_prop(kn, 'entry', struct.pack('>I', 0x01000000))

    repl = {
        b'kernel': open(kimg, 'rb').read(),
        fdt_name.encode(): open(dtb, 'rb').read(),
    }
    plan = []
    for node in images_node.children:
        if b'data-position' not in node.props:
            continue
        blob = repl.get(node.name.encode())
        if blob is None:
            blob = f.img_blob(node.name)
        plan.append((node, blob))

    for node, blob in plan:
        set_prop(node, 'data-size', struct.pack('>I', len(blob)))
        for c in node.children:
            if not c.name.startswith('hash'):
                continue
            algo = c.props.get(b'algo', (0, 0, b''))[2].rstrip(b'\x00').decode('latin-1')
            d = digest(algo, blob)
            if d is None or len(d) != len(c.props[b'value'][2]):
                continue
            set_prop(c, 'value', d)

    struct_blk, strings_blk, voff = fit_rebuild.serialize(f.root)
    off_struct = HDR_SIZE + RSV_SIZE
    off_strings = off_struct + len(struct_blk)
    total_fdt = off_strings + len(strings_blk)

    cur = total_fdt
    patches = []
    for node, blob in plan:
        pad = (-cur) % 4
        cur += pad
        patches.append((voff[(id(node), b'data-position')], cur))
        cur += len(blob)
    total_size = cur

    struct_buf = bytearray(struct_blk)
    for off, val in patches:
        struct_buf[off:off + 4] = struct.pack('>I', val)

    hdr = struct.pack('>10I', FDT_MAGIC, total_size, off_struct, off_strings,
                      HDR_SIZE, 17, 16, 0, len(strings_blk), len(struct_blk))
    out = bytearray()
    out.extend(hdr)
    out.extend(b'\x00' * RSV_SIZE)
    out.extend(struct_buf)
    out.extend(strings_blk)
    for node, blob in plan:
        de = voff[(id(node), b'data-position')]
        pos = struct.unpack('>I', struct_buf[de:de + 4])[0]
        while len(out) < pos:
            out.append(0)
        out.extend(blob)

    open(dst, 'wb').write(bytes(out))
    print('images 保留: %s' % ', '.join('%s(%d)' % (n.name, len(b)) for n, b in plan))
    print('kernel %d -> %d; %s %d -> %d' % (
        old_ksize, len(repl[b'kernel']), fdt_name, old_fsize, len(repl[fdt_name.encode()])))
    print('写出 %s: %d 字节 (%.2f MB)' % (dst, len(out), len(out) / 1048576.0))
    if len(out) > 11173888:
        print('[FAIL] 超过 bootfs1 静态卷 11,173,888 B')
        sys.exit(3)
    print('[OK] 小于 bootfs1 卷 %d 字节' % (11173888 - len(out)))


if __name__ == '__main__':
    main()
