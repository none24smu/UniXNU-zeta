#!/usr/bin/env python3
"""Connect package/ZetaSandbox.c to the kernel kit's Sandbox extension (macOS 26.5): it lets the extension load iOS's own sandbox
profiles beside its 14 and use them for iOS's programs. patch-sandbox.py KERNEL, with report.json beside it"""
import json, struct, subprocess, sys
from pathlib import Path

path = Path(sys.argv[1]); data = bytearray(path.read_bytes())
symbols = {}
for line in subprocess.run(['llvm-nm', str(path)], capture_output=True, text=True, check=True).stdout.splitlines():
    part = line.split()
    if len(part) == 3 and part[1] in 'TtDdSs': symbols.setdefault(part[2], int(part[0], 16))
segments = []; at = 32
for _ in range(struct.unpack_from('<I', data, 16)[0]):
    kind, size = struct.unpack_from('<II', data, at)
    if kind == 0x19: segments.append(struct.unpack_from('<QQQQ', data, at+24))
    at += size
def offset(address): return next(o+address-v for v, _, o, n in segments if v <= address < v+n)
def word(address): return struct.unpack_from('<I', data, offset(address))[0]
def put(address, value): struct.pack_into('<I', data, offset(address), value)
def target(address):
    distance = word(address) & 0x3ffffff; return address+4*(distance-(distance >> 25 << 26))

# where the extension's code lies: the prelink step's own report
code = [child for group in json.loads((path.parent/'report.json').read_text())['layout']['groups'] for child in group['children']
        if child['module'] == 'com.apple.security.sandbox' and child['segment'] == '__TEXT_EXEC']
if len(code) != 1: sys.exit('Sandbox: not in the list of extensions')
base = code[0]['new_va']-code[0]['original_va']

FUNCTIONS = dict(collection_init=0x61b44, builtin_register=0x65530, builtin_lookup=0x65b10, profile_release=0x505e4, entitlement=0x5ffe0, string=0x68d40)
CALLS = ((0x42b08, FUNCTIONS['collection_init'], '_hook_collection_init'), (0x57a88, FUNCTIONS['entitlement'], '_hook_entitlement'),
         (0x58124, 0x7b764, '_hook_platform'), (0x65c30, FUNCTIONS['builtin_lookup'], '_hook_builtin_lookup'), (0x40810, FUNCTIONS['builtin_lookup'], '_hook_builtin_lookup'))
for place, old, new in CALLS:
    place += base
    if word(place) >> 26 != 0x25 or target(place) != base+old: sys.exit(f'Sandbox: not the expected code at {place-base:#x}')
    put(place, 0x94000000 | (symbols[new]-place) >> 2 & 0x3ffffff)
# A profile may extend another one of its list. The test only knows macOS's own list (b.eq -> b); a search only ever finds built-in ones.
if word(base+0x60a38) != 0x54000000 | (0x60ae4-0x60a38) >> 2 << 5: sys.exit('Sandbox: not the expected code at 0x60a38')
put(base+0x60a38, 0x14000000 | (0x60ae4-0x60a38) >> 2)
table = offset(symbols['_zeta_sandbox_functions'])
if struct.unpack_from('<6Q', data, table) != (1,)*6: sys.exit('Sandbox: the table is not empty')
struct.pack_into('<6Q', data, table, *(base+f for f in FUNCTIONS.values()))
path.write_bytes(data); print(f'the Sandbox extension at {base:#x} loads the iOS profiles')
