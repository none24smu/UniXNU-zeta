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


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--shell', type=Path, required=True); p.add_argument('--plugin', type=Path, required=True)
    p.add_argument('--output', type=Path, default=Path(__file__).resolve().parents[1]/'inputs/userland'); a = p.parse_args()
    out = a.output; bundle = out/'NativeAdrenoMetal.bundle'; (bundle/'_CodeSignature').mkdir(parents=True, exist_ok=True)
    for name in ('ZetaDash', 'ZetaShellAgent', 'display-control'): (out/name).write_bytes(platform((a.shell/name).read_bytes()))
    source = a.plugin/'NativeAdrenoMetal.bundle'; data = bytearray((source/'NativeAdrenoMetal').read_bytes())
    info = plistlib.loads((source/'Info.plist').read_bytes()); info['CFBundleExecutable'] = 'NativeAdrenoMetal.sm8350'
    info = plistlib.dumps(info, fmt=plistlib.FMT_XML, sort_keys=False)
    listing = plistlib.loads((source/'_CodeSignature/CodeResources').read_bytes())
    listing['files']['Info.plist'] = hashlib.sha1(info).digest()
    listing['files']['NativeAdrenoMetal'] = hashlib.sha1(data).digest()
    listing['files2']['NativeAdrenoMetal'] = {'hash2': hashlib.sha256(data).digest()}
    driver = (source/'libvulkan_freedreno.dylib').read_bytes()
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
