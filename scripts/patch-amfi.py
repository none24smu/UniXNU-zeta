#!/usr/bin/env python3
"""The kernel kit's AMFI is the macOS one. It refuses programs of a fixed list unless they carry a macOS entitlement with a
minimum version (com.apple.private.amfi.version-restriction). iOS's trustd is on the list by name and has no such entitlement, so it
is killed at every start, no certificate can be checked and no app is installed. Leave out that one rule; the others stay."""
import struct, sys
from pathlib import Path

path = Path(sys.argv[1]); data = bytearray(path.read_bytes())
# the rule's function: bti c; tbnz w1, #26, +12; mov w0, #1; ret - it allows every program without the flag in w1
rule = struct.pack('<4I', 0xd503245f, 0x37d00061, 0x52800020, 0xd65f03c0); at = data.find(rule)
if b'com.apple.private.amfi.version-restriction\0' not in data or at < 0 or at & 3 or data.find(rule, at+4) >= 0:
    sys.exit('AMFI: not the expected code')
struct.pack_into('<I', data, at+4, 0xd503201f)
path.write_bytes(data); print(f'AMFI no longer asks for macOS version entitlements (file offset {at:#x})')
