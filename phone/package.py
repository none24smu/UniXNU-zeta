#!/usr/bin/env python3
"""Turn the Userland workflow's artifacts into inputs/userland: what gets installed on the phone.

  package.py --shell DIR --plugin DIR [--output inputs/userland]

The programs get Apple's platform marking in their ad-hoc signature (iOS starts nothing else as a daemon), and the plugin is
bound to an Info.plist naming it NativeAdrenoMetal.sm8350. No code page changes, and all page hashes stay valid.
"""
import argparse, hashlib, plistlib, struct
from pathlib import Path


def directory(data):
    """Offset of the SHA-256 code directory of a thin arm64 Mach-O."""
    at = 32
    for _ in range(struct.unpack_from('<I', data, 16)[0]):
        kind, size = struct.unpack_from('<II', data, at)
        if kind == 0x1d: base = struct.unpack_from('<I', data, at+8)[0]; break
        at += size
    for i in range(struct.unpack_from('>I', data, base+8)[0]):
        cd = base+struct.unpack_from('>I', data, base+16+8*i)[0]
        if data[cd:cd+4] == b'\xfa\xde\x0c\x02' and data[cd+37] == 2: return cd
    raise SystemExit('no SHA-256 code directory')


def platform(data):
    data = bytearray(data); cd = directory(data)
    struct.pack_into('>I', data, cd+12, struct.unpack_from('>I', data, cd+12)[0] | 0x10000); data[cd+38] = 26
    return bytes(data)


def drop_absent(data):
    """Take the optional names no library is named for out of the driver's bind list, and sign its pages again. Mesa's tables name
    thousands of Vulkan functions a driver may leave out. iOS looks each of them up in every loaded library (5 to 8 seconds on the
    Duo, in every program that draws) only to store the zero that is in the file already."""
    b = bytearray(data); segments = []; at = 32; q = 0
    for _ in range(struct.unpack_from('<I', b, 16)[0]):
        kind, size = struct.unpack_from('<II', b, at)
        if kind == 0x19: segments.append(struct.unpack_from('<Q', b, at+40)[0])     # file offset
        if kind & 0x7fffffff == 0x22: q, length = struct.unpack_from('<II', b, at+16)
        at += size
    if not q: raise SystemExit('libvulkan_freedreno.dylib: linked without the older kind of name list (-no_fixup_chains)')
    start, end = q, q+length
    def number():
        nonlocal q
        value = shift = 0
        while True:
            x = b[q]; q += 1; value |= (x & 127) << shift; shift += 7
            if x < 128: return value
    def packed(value):
        out = b''
        while True:
            x = value & 127; value >>= 7; out += bytes([x | (128 if value else 0)])
            if not value: return out
    mask = (1 << 64)-1; library = segment = where = flags = 0; name = b''; kept = []; dropped = []
    def bind(step):
        nonlocal where
        (dropped if library == -2 and flags & 1 else kept).append((library, name, flags, segment, where)); where = (where+8+step) & mask
    while q < end:
        op, low = b[q] & 0xf0, b[q] & 15; q += 1
        if op == 0: break
        elif op == 0x10: library = low
        elif op == 0x20: library = number()
        elif op == 0x30: library = low-16 if low else 0
        elif op == 0x40: stop = b.index(0, q); name = bytes(b[q:stop]); flags = low; q = stop+1
        elif op == 0x50 and low == 1: pass
        elif op == 0x70: segment = low; where = number()
        elif op == 0x80: where = (where+number()) & mask
        elif op == 0x90: bind(0)
        elif op == 0xa0: bind(0); where = (where+number()) & mask
        elif op == 0xb0: bind(8*low)
        elif op == 0xc0:
            count, step = number(), number()
            for _ in range(count): bind(step)
        else: raise SystemExit(f'libvulkan_freedreno.dylib: bind opcode {op | low:#x}')
    for _, name, _, segment, where in dropped:
        if any(b[segments[segment]+where:segments[segment]+where+8]): raise SystemExit(f'{name.decode()} has a value of its own')
    if {d[1] for d in dropped} & {k[1] for k in kept}: raise SystemExit('a dropped name is also bound to a library')
    new = b''; last = None
    for library, name, flags, segment, where in kept:
        if last is None or last[0] != library:
            new += bytes([0x10 | library]) if 0 <= library < 16 else bytes([0x30 | (library & 15)]) if library < 0 else b'\x20'+packed(library)
        if last is None or last[1:] != (name, flags): new += bytes([0x40 | flags])+name+b'\0'
        if last is None: new += b'\x51'
        new += bytes([0x70 | segment])+packed(where)+b'\x90'; last = (library, name, flags)
    if len(new) >= length: raise SystemExit('the shorter bind list does not fit')
    b[start:end] = new.ljust(length, b'\0'); print(f'libvulkan_freedreno.dylib: {len(dropped)} absent names taken out, {len(kept)} kept')
    cd = directory(b); first, = struct.unpack_from('>I', b, cd+16); count, limit = struct.unpack_from('>II', b, cd+28); page = 1 << b[cd+39]
    for i in range(count): b[cd+first+32*i:cd+first+32*i+32] = hashlib.sha256(b[i*page:min((i+1)*page, limit)]).digest()
    return bytes(b)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--shell', type=Path, required=True); p.add_argument('--plugin', type=Path, required=True)
    p.add_argument('--output', type=Path, default=Path(__file__).resolve().parents[1]/'inputs/userland'); a = p.parse_args()
    out = a.output; bundle = out/'NativeAdrenoMetal.bundle'; (bundle/'_CodeSignature').mkdir(parents=True, exist_ok=True)
    for name in ('ZetaDash', 'ZetaShellAgent', 'display-control', 'zeta-orient'): (out/name).write_bytes(platform((a.shell/name).read_bytes()))
    source = a.plugin/'NativeAdrenoMetal.bundle'; data = bytearray((source/'NativeAdrenoMetal').read_bytes())
    info = plistlib.loads((source/'Info.plist').read_bytes()); info['CFBundleExecutable'] = 'NativeAdrenoMetal.sm8350'
    info = plistlib.dumps(info, fmt=plistlib.FMT_XML, sort_keys=False)
    listing = plistlib.loads((source/'_CodeSignature/CodeResources').read_bytes())
    listing['files']['Info.plist'] = hashlib.sha1(info).digest()
    listing['files']['NativeAdrenoMetal'] = hashlib.sha1(data).digest()
    listing['files2']['NativeAdrenoMetal'] = {'hash2': hashlib.sha256(data).digest()}
    driver = drop_absent((source/'libvulkan_freedreno.dylib').read_bytes())
    for key, algorithm in (('files', 'sha1'), ('files2', 'sha256')):
        old = listing[key]['libvulkan_freedreno.dylib']; new = hashlib.new(algorithm, driver).digest()
        if isinstance(old, dict): old['hash' if algorithm == 'sha1' else 'hash2'] = new
        else: listing[key]['libvulkan_freedreno.dylib'] = new
    listing = plistlib.dumps(listing, fmt=plistlib.FMT_XML, sort_keys=False)
    cd = directory(data); hashes = cd+struct.unpack_from('>I', data, cd+16)[0]
    for slot, content in ((1, info), (3, listing)): data[hashes-32*slot:hashes-32*slot+32] = hashlib.sha256(content).digest()
    (bundle/'NativeAdrenoMetal.sm8350').write_bytes(data); (bundle/'Info.plist').write_bytes(info)
    (bundle/'_CodeSignature/CodeResources').write_bytes(listing)
    (bundle/'libvulkan_freedreno.dylib').write_bytes(driver)
    (out/'NativeAdrenoMetal.clients').write_bytes((a.plugin/'NativeAdrenoMetal.clients').read_bytes())
    (out/'NativeAdrenoMetal.publish').write_text('1\n')


if __name__ == '__main__': main()
