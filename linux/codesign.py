#!/usr/bin/env python3
"""The part of Apple's codesign this build needs, for Linux: ad-hoc signatures of arm64 programs, libraries and flat bundles.

  codesign --force --sign - [--options runtime] [--pagesize 4096] [--identifier NAME] [--entitlements FILE] PATH
  codesign --display --verbose=4 PATH        the hash the phone's trust list needs, as "CDHash="
  codesign -d --entitlements :- PATH         its entitlements
  codesign --verify PATH                     every page and every sealed file against the signature
"""
import hashlib, plistlib, struct, sys
from pathlib import Path

# What an entitlement adds to a program's flags (cs_blobs.h, CS_EXECSEG_*).
RIGHTS = {'get-task-allow': 0x10, 'com.apple.private.cs.debugger': 0x20, 'dynamic-codesigning': 0x40,
          'com.apple.private.skip-library-validation': 0x80, 'com.apple.private.amfi.can-load-cdhash': 0x100,
          'com.apple.private.amfi.can-execute-cdhash': 0x200}
SEGMENT, SIGNATURE, BUILD_VERSION, EXECUTE = 0x19, 0x1d, 0x32, 2


class Program:
    def __init__(self, path):
        self.path = path; self.data = bytearray(path.read_bytes())
        if struct.unpack_from('<II', self.data) != (0xfeedfacf, 0x100000c): sys.exit(f'{path}: not a thin arm64 program')

    def commands(self):
        at = 32
        for _ in range(struct.unpack_from('<I', self.data, 16)[0]):
            kind, size = struct.unpack_from('<II', self.data, at); yield at, kind; at += size

    def segment(self, name):
        return next(at for at, kind in self.commands() if kind == SEGMENT and self.data[at+8:at+24].rstrip(b'\0') == name)

    def signature(self):
        """{slot: blob} of the signature, and where it starts."""
        for at, kind in self.commands():
            if kind != SIGNATURE: continue
            start, = struct.unpack_from('<I', self.data, at+8); blobs = {}
            for i in range(struct.unpack_from('>I', self.data, start+8)[0]):
                slot, where = struct.unpack_from('>II', self.data, start+12+8*i); where += start
                blobs[slot] = bytes(self.data[where:where+struct.unpack_from('>I', self.data, where+4)[0]])
            return blobs, start
        return None, len(self.data)

    def unsign(self):
        for at, kind in self.commands():
            if kind != SIGNATURE: continue
            start, = struct.unpack_from('<I', self.data, at+8); count, size = struct.unpack_from('<II', self.data, 16)
            if at+16 != 32+size: sys.exit(f'{self.path}: the signature is not the last load command')
            self.data[at:at+16] = bytes(16); struct.pack_into('<II', self.data, 16, count-1, size-16); del self.data[start:]
            return

    def sign(self, identifier, entitlements, runtime, page, sealed):
        """sealed: contents of {1: Info.plist, 3: CodeResources} for a bundle's program."""
        self.unsign(); b = self.data; count, size = struct.unpack_from('<II', b, 16); end = 32+size
        first = min(struct.unpack_from('<I', b, at+72+80*i+48)[0] or len(b) for at, kind in self.commands() if kind == SEGMENT
                    for i in range(struct.unpack_from('<I', b, at+64)[0]))
        if end+16 > first or any(b[end:end+16]): sys.exit(f'{self.path}: no room for the signature command')
        b += bytes(-len(b) % 16); limit = len(b); main = struct.unpack_from('<I', b, 12)[0] == EXECUTE
        blobs = {2: struct.pack('>III', 0xfade0c01, 12, 0)}; special = {**sealed, 2: blobs[2]}
        if entitlements is not None:
            text = plistlib.dumps(entitlements); blobs[5] = struct.pack('>II', 0xfade7171, 8+len(text))+text
            blobs[7] = (lambda d: struct.pack('>II', 0xfade7172, 8+len(d))+d)(der(entitlements)); special.update({5: blobs[5], 7: blobs[7]})
        name = identifier.encode()+b'\0'; fixed = 96 if runtime else 88; pages = -(-limit//page); slots = max(special)
        hashes = fixed+len(name)+32*slots; length = hashes+32*pages; order = [0, *sorted(blobs), 0x10000]
        blobs[0x10000] = struct.pack('>II', 0xfade0b01, 8)
        total = 12+8*len(order)+length+sum(map(len, blobs.values())); total += -total % 16
        struct.pack_into('<IIII', b, end, SIGNATURE, 16, limit, total); struct.pack_into('<II', b, 16, count+1, size+16)
        link = self.segment(b'__LINKEDIT'); used = limit+total-struct.unpack_from('<Q', b, link+40)[0]
        struct.pack_into('<Q', b, link+48, used); struct.pack_into('<Q', b, link+32, (used+0x3fff) & ~0x3fff)
        text = struct.unpack_from('<QQ', b, self.segment(b'__TEXT')+40)
        allow = sum(flag for name, flag in RIGHTS.items() if (entitlements or {}).get(name) is True)
        cd = struct.pack('>9I', 0xfade0c02, length, 0x20500 if runtime else 0x20400, 0x10002 if runtime else 2, hashes, fixed, slots, pages, limit)
        cd += bytes([32, 2, 0, page.bit_length()-1])+bytes(24)+struct.pack('>QQQ', *text, (1 | allow) if main else 0)
        if runtime: cd += struct.pack('>II', next(struct.unpack_from('<I', b, at+16)[0] for at, kind in self.commands() if kind == BUILD_VERSION), 0)
        cd += name+b''.join(digest(special[slot]) if slot in special else bytes(32) for slot in range(slots, 0, -1))
        cd += b''.join(digest(b[i:min(i+page, limit)]) for i in range(0, limit, page)); blobs[0] = cd
        table = body = b''; at = 12+8*len(order)
        for slot in order: table += struct.pack('>II', slot, at); body += blobs[slot]; at += len(blobs[slot])
        b += (struct.pack('>III', 0xfade0cc0, at, len(order))+table+body).ljust(total, b'\0'); self.path.write_bytes(b)

    def verify(self, sealed):
        blobs, _ = self.signature()
        if not blobs: sys.exit(f'{self.path}: not signed')
        cd = blobs[0]; hashes, _, slots, pages, limit = struct.unpack_from('>5I', cd, 16); page = 1 << cd[39]
        for i in range(pages):
            if cd[hashes+32*i:hashes+32*i+32] != digest(self.data[i*page:min((i+1)*page, limit)]): sys.exit(f'{self.path}: page {i} was changed')
        for slot, content in {**sealed, **{k: v for k, v in blobs.items() if 0 < k < 0x1000}}.items():
            if slot > slots or cd[hashes-32*slot:hashes-32*slot+32] != digest(content): sys.exit(f'{self.path}: part {slot} was changed')


def digest(data): return hashlib.sha256(data).digest()


def der(value, top=True):
    """Entitlements as iOS reads them: a dictionary is a set of (key, value) pairs in key order."""
    def item(tag, body):
        n = len(body); size = bytes([n]) if n < 128 else (lambda s: bytes([128 | len(s)])+s)(n.to_bytes((n.bit_length()+7)//8, 'big'))
        return bytes([tag])+size+body
    if isinstance(value, bool): return item(1, b'\xff' if value else b'\0')
    if isinstance(value, int): return item(2, value.to_bytes(value.bit_length()//8+1, 'big', signed=True))
    if isinstance(value, str): return item(12, value.encode())
    if isinstance(value, list): return item(0x30, b''.join(der(v, False) for v in value))
    if isinstance(value, dict):
        pairs = item(0xb0, b''.join(item(0x30, der(k, False)+der(value[k], False)) for k in sorted(value, key=str.encode)))
        return item(0x70, item(2, b'\1')+pairs) if top else pairs
    sys.exit(f'entitlements cannot hold {type(value).__name__}')


def bundle(path):
    """The program of a flat bundle, its Info.plist and the list of the bundle's other files."""
    info = (path/'Info.plist').read_bytes(); program = path/plistlib.loads(info)['CFBundleExecutable']; files = {}; files2 = {}
    for f in sorted(p for p in path.rglob('*') if p.is_file() and p != program and '_CodeSignature' not in p.parts):
        name = f.relative_to(path).as_posix(); data = f.read_bytes(); files[name] = hashlib.sha1(data).digest()
        if name != 'Info.plist': files2[name] = {'hash2': digest(data)}
    rules = {'^.*': True, '^version.plist$': True}; rules2 = {'^.*': True, '^Info\\.plist$': {'omit': True, 'weight': 20.0}}
    return program, info, plistlib.dumps({'files': files, 'files2': files2, 'rules': rules, 'rules2': rules2}, sort_keys=False)


def main():
    words = sys.argv[1:]; option = {}; paths = []; takes = {'--sign': 's', '-s': 's', '--options': 'o', '--pagesize': 'p', '--identifier': 'i', '-i': 'i', '--entitlements': 'e'}
    while words:
        word = words.pop(0)
        if word in takes: option[takes[word]] = words.pop(0)
        elif word in ('--display', '-d'): option['d'] = True
        elif word == '--verify': option['v'] = True
        elif word.startswith('-'): continue
        else: paths.append(Path(word))
    for path in paths:
        sealed = {}; program = path
        if path.is_dir():
            program, info, listing = bundle(path); resources = path/'_CodeSignature/CodeResources'
            if 's' in option: resources.parent.mkdir(exist_ok=True); resources.write_bytes(listing)
            if (seal := plistlib.loads(resources.read_bytes()))['files2'] != plistlib.loads(listing)['files2']: sys.exit(f'{path}: a sealed file was changed')
            sealed = {1: info, 3: resources.read_bytes()}
        if program.read_bytes()[:4] == b'\x7fELF': continue     # a helper that runs on this computer needs no signature
        one = Program(program)
        if 's' in option:
            if option['s'] != '-': sys.exit('only ad-hoc signatures (--sign -) are made here')
            rights = plistlib.loads(Path(option['e']).read_bytes()) if 'e' in option else None
            one.sign(option.get('i', path.stem), rights, option.get('o') == 'runtime', int(option.get('p', 4096)), sealed)
        if 'v' in option: one.verify(sealed)
        if 'd' in option and option.get('e') == ':-': sys.stdout.buffer.write(one.signature()[0][5][8:])
        elif 'd' in option:
            cd = one.signature()[0][0]; name = cd[struct.unpack_from('>I', cd, 20)[0]:]
            print(f'Executable={program}\nIdentifier={name[:name.index(0)].decode()}\nCDHash={digest(cd).hex()[:40]}\nSignature=adhoc\nPage size={1 << cd[39]}', file=sys.stderr)


if __name__ == '__main__': main()
