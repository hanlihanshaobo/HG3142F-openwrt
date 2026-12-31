#!/usr/bin/env python3
"""Exercise the host build against synthetic FiberHome configuration records."""
import json
from pathlib import Path
import struct
import subprocess
import tempfile
import zlib


def record(kind, body=b"", obj=0, version=1):
    size = 20 + len(body)
    tag = 0x20 if kind == 4 else 0xe0
    header = struct.pack("<2sBBIIII", b"\x85\x19", kind, tag, size, 0, obj, version)
    return header + body + bytes(-size % 4)


def name(obj, label, version=1):
    return record(1, struct.pack("<I4xB11x", obj, len(label)) + label, version=version)


def payload(obj, version, fields, compressed=False):
    text = "".join(f"config key '{key}'\n option value '{val}'\n"
                   for key, val in fields.items()).encode()
    data = zlib.compress(text) if compressed else text
    return record(2, struct.pack("<8xI36x", len(text)) + data, obj, version)


def test():
    src = Path(__file__).resolve().parents[1] / "package/hg3142f-cfgstore/src"
    with tempfile.TemporaryDirectory() as folder:
        exe = Path(folder) / "cfgstore"
        image = Path(folder) / "fixture"
        subprocess.run(["cc", "-O2", "-Wall", "-Wextra", "-Werror",
                        src / "hg3142f-cfgstore.c", src / "puff.c", "-o", exe], check=True)
        for start in (0x40000, 0x60000):
            for compressed in (False, True):
                fields = dict(brmac="02:00:00:00:00:01", SerialNumber='A"B',
                              GPONPassWord="test-secret", ManufacturerOUI="TEST")
                chain = b"".join([
                    payload(7, 6, dict(brmac=fields["brmac"], Apei="extra")),
                    record(4, bytes(496)),
                    name(7, b"factory_conf"),
                    name(8, b"factory_conf"),
                    name(8, b"other", 2),
                    payload(7, 4, fields, compressed),
                    payload(7, 3, dict(fields, SerialNumber="older")),
                    payload(8, 8, dict(fields, SerialNumber="other", pon_flag="wrong")),
                ])
                image.write_bytes(bytes(start) + chain)
                for args in ([], ["--json"]):
                    result = subprocess.check_output([exe, *args, image])
                    assert b"test-secret" not in result
                    if args:
                        obj = json.loads(result)
                        assert obj["sn"] == fields["SerialNumber"]
                        assert obj["mac"] == fields["brmac"] and obj["apei"] == "extra"
                        assert obj["has_gpon_password"] and "gpon_password" not in obj
                        assert obj["status"] == "ok" and not obj["pon_flag"]
                for broken in (chain[:-8], record(4) * 8, chain.replace(b"factory_conf", b"other_config")):
                    image.write_bytes(bytes(start) + broken)
                    ret = subprocess.run([exe, "--json", image], capture_output=True)
                    assert ret.returncode == 2 and json.loads(ret.stdout)["status"] == "error"
    print("HG3142F cfgstore: record chains and identity selection verified")


if __name__ == "__main__":
    test()
