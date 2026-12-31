#!/usr/bin/env python3
"""Check the slot, volume map, kernel, rootfs and drivers before publishing."""
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys

VENDOR = Path(__file__).resolve().parents[1] / "vendor"
MODULES = "lib/modules/4.19.235/"


def require(ok, message):
    if not ok:
        raise SystemExit(message)


def check_pkg(path, parts):
    data = path.read_bytes()
    expected = struct.pack("<4sIII16x", b"HGUP", 1, 1, len(parts))
    require(data[:32] == expected, f"{path}: wrong header")
    pos = 32 + 48 * len(parts)
    for i, (volume, payload) in enumerate(parts):
        entry = struct.pack("<IIII32s", volume, pos, len(payload), 0,
                            hashlib.sha256(payload).digest())
        require(data[32 + i * 48:80 + i * 48] == entry, f"{path}: bad vol{volume} entry")
        end = pos + len(payload)
        require(data[pos:end] == payload, f"{path}: bad vol{volume} payload")
        pos = (end + 3) & ~3
        require(data[end:pos] == bytes(pos - end), f"{path}: bad padding")
    require(len(data) == pos, f"{path}: unexpected length")


def listing(image):
    out = subprocess.check_output(["unsquashfs", "-l", "-no-progress", image], text=True)
    return {s.split("/", 1)[1] for s in out.splitlines() if s.startswith("squashfs-root/")}


def extract(image, name):
    return subprocess.check_output(["unsquashfs", "-cat", image, name])


def main(folder):
    subprocess.run(["sha256sum", "-c", "SHA256SUMS"], cwd=VENDOR, check=True)
    image = folder / "rootfs1-419.squashfs"
    root = image.read_bytes()
    fit = (VENDOR / "bootfs1-vendor.fit").read_bytes()
    require(fit.startswith(b"\xd0\x0d\xfe\xed"), "Invalid FIT")
    require(len(root) >= 96 and root.startswith(b"hsqs") and
            struct.unpack_from("<H", root, 20)[0] == 4 and
            struct.unpack_from("<I", root, 12)[0] == 131072,
            "Expected SquashFS/XZ with 128 KiB blocks")
    require(not struct.unpack_from("<H", root, 24)[0] & (1 << 10),
            "Expected default XZ options without BCJ; rebuild tools/squashfskit4")
    check_pkg(folder / "hg3142f-slot1-full.pkg", [(3, fit), (4, root)])
    check_pkg(folder / "hg3142f-rootfs.pkg", [(4, root)])
    names = listing(image)
    required = {
        "dev/console", "sbin/init", "sbin/procd", "sbin/insmod", "sbin/kmodloader",
        "sbin/fw3", "usr/sbin/iptables", "usr/sbin/ip6tables", "etc/rc.d/S19firewall",
        "etc/rc.d/S20network", "etc/rc.d/S50uhttpd", "etc/opkg/distfeeds.conf",
        "sbin/mount_root", "lib/libfstools.so", "sbin/rpcd", "usr/sbin/uhttpd",
        "www/cgi-bin/luci", "usr/lib/lua/luci/i18n/base.zh-cn.lmo",
        "www/luci-static/resources/view/network/pon.js", "usr/sbin/hg3142f-cfgstore",
        "usr/sbin/hg3142f-pon-status", "etc/rc.d/S19bcm-vendor", "etc/rc.d/S99pon",
        "etc/board.d/02_network", "etc/config/pon", "lib/preinit/03_hg3142f",
        "etc/uci-defaults/89-hg3142f-factory-mac", "etc/uci-defaults/90-hg3142f-pon-wan",
        "root/pon/pon50-up.sh", "root/pon/fhdrv_gpon_drv.ko",
    }
    require(not required - names, f"Missing: {sorted(required - names)}")
    require("usr/lib/uhttpd_lua.so" not in names, "Expected CGI-only uhttpd")
    require("etc/config/network" not in names, "Static network file overrides board defaults")
    require(b"DISTRIB_TARGET='bcmbca/generic'" in extract(image, "etc/openwrt_release"),
            "Unexpected target")
    feeds = extract(image, "etc/opkg/distfeeds.conf")
    require(b"/targets/" not in feeds and b"/packages/arm_cortex-a7/base" in feeds,
            "Unexpected opkg feed for vendor kernel")
    require(b"option enabled '0'" in extract(image, "etc/config/pon"), "PON must default off")
    require(b'"lan0 lan1 lan2 lan3" "gpondef"' in extract(image, "etc/board.d/02_network"),
            "Unexpected LAN/WAN configuration")
    vendor_image = VENDOR / "rootfs-vendor.squashfs"
    drivers = {p for p in listing(vendor_image) if p.startswith(MODULES) and p.endswith(".ko")}
    installed = {p for p in names if p.startswith("lib/modules/") and p.endswith(".ko")}
    require(installed == drivers and MODULES + "extra/bcm_enet.ko" in drivers,
            f"Driver mismatch: {sorted(installed ^ drivers)}")
    for path in sorted(drivers):
        require(extract(image, path) == extract(vendor_image, path), f"Changed module: {path}")
    require(extract(image, "root/pon/fhdrv_gpon_drv.ko") ==
            (VENDOR / "pon/fhdrv_gpon_drv.ko").read_bytes(), "Changed PON module")
    require(extract(image, "root/pon/pon50-up.sh") ==
            (VENDOR / "pon/pon50-up.sh").read_bytes(), "Changed PON startup script")
    app = VENDOR.parent / "package/luci-app-hg3142f-pon"
    menu = "usr/share/luci/menu.d/luci-app-hg3142f-pon.json"
    view = "luci-static/resources/view/network/pon.js"
    for target, source in [
        ("www/" + view, "htdocs/" + view), (menu, "root/" + menu),
        ("usr/sbin/hg3142f-pon-status", "root/usr/sbin/hg3142f-pon-status"),
    ]:
        require(extract(image, target) == (app / source).read_bytes(), f"Stale {target}")
    routes = json.loads(extract(image, menu))
    for page in ("status", "hardware", "config", "diagnostics"):
        entry = routes["admin/onu/" + page]
        require(entry["action"] == {"type": "view", "path": "network/pon"} and
                entry["depends"]["acl"] == ["luci-app-hg3142f-pon"], f"Unexpected ONU route: {page}")
    print(f"HGUP slot 1: FIT and both rootfs payloads verified, {len(drivers)} vendor modules")


if __name__ == "__main__":
    main(Path(sys.argv[1]) if len(sys.argv) == 2 else Path("out"))
