#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Probe BCM6855 Runner firmware words with the BCM6856 GEN4 (v41) disassembler.

Usage:
  python3 tools/rnr_isa_probe.py <runner_fw_N.c> [path/to/rnr-asm.py]

The vendor GPL SDK ships the Runner microcode as a C array
(port/sdk-bcm96855/sdk/rdp/projects/PON_6855_FC/firmware_bin/runner_fw_N.c).
crysister's bcm6856-rnr-offload assembler (GPL-2.0-or-later) can disassemble
it; the ratio of [PROVEN] instructions estimates ISA compatibility.
"""

import re
import struct
import subprocess
import sys


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 2

    src = argv[1]
    asm = argv[2] if len(argv) > 2 else 'rnr-asm.py'
    text = open(src, encoding='utf-8', errors='ignore').read()
    words = [int(x, 16) for x in re.findall(r'0x([0-9A-Fa-f]{8})', text)]
    if not words:
        print('no 32-bit hex words found in', src)
        return 1
    print('words:', len(words), 'first:', [hex(w) for w in words[:8]])

    blob = b''.join(struct.pack('>I', w) for w in words)
    tmp = src + '.be.bin'
    open(tmp, 'wb').write(blob)

    r = subprocess.run([sys.executable, asm, 'disasm', tmp],
                       capture_output=True, text=True)
    out = r.stdout
    proven = out.count('[PROVEN')
    unver = out.count('[UNVERIFIED')
    total = proven + unver
    print('disasm rc=%d lines=%d proven=%d unverified=%d (%.1f%% proven)' % (
        r.returncode, len(out.splitlines()), proven, unver,
        100.0 * proven / total if total else 0.0))
    if r.returncode != 0:
        print(r.stderr[-500:])
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
