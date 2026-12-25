#!/usr/bin/env python3
"""AppleImage4 waits without end for an IOAESAccelerator, which this phone does not have, and as long as it waits the I/O Registry
is never quiet and iOS stays at the Apple logo. Make its start function return after it has asked for the notification."""
import struct, sys
from pathlib import Path

path = Path(sys.argv[1]); data = bytearray(path.read_bytes()); word = lambda at: struct.unpack_from('<I', data, at)[0]
start = struct.pack('<2I', 0xaa0003f5, 0x92800001); found = []; at = data.find(start)     # mov x21, x0; mov x1, #-1 (no end)
while at >= 0:
    w = struct.unpack_from('<6I', data, at)
    if w[2] >> 26 == 0x25 and w[3] & 0xff00001f == 0xb4000000 and w[4:] == (0xaa0003f4, 0xaa1303e0): found.append(at)
    at = data.find(start, at+4)
tail = (0xa9427bfd, 0xa9414ff4, 0xa8c357f6)                                               # the function's last three loads
if len(found) != 1 or tuple(word(found[0]+0x5c+4*i) for i in range(3)) != tail: sys.exit('AppleImage4: not the expected code')
at = found[0]
struct.pack_into('<2I', data, at+8, 0xd503201f, 0xd503201f)
struct.pack_into('<4I', data, at+0x3c, *tail, 0xd65f03c0)
path.write_bytes(data); print(f'AppleImage4 no longer waits (file offset {at:#x})')
