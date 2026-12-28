#!/usr/bin/env python3
"""Apple's iOS sandbox profiles, from the kernel of your own IPSW, in the form the macOS 26.5 Sandbox extension reads.

Both kernels keep their built-in profiles as one compiled collection of the same format. What differs is the order of the operations,
the numbers of the kernel's message routines, and two names that exist in both lists. package/ZetaSandbox.c loads the result.
"""
import hashlib, struct, sys

# where the iOS 27.1 (24A94425) kernel and the kernel kit's extension keep their collections
IOS, IOS_BYTES, IOS_BASE = 0xbc3110, 0xb633e, 0xfffffe0007004000
MAC, MAC_OPERATIONS = 0x1d380, 0xffd48
ROUTINES = struct.pack('<12I', 200, 201, 202, 203, 204, 205, 206, 207, 209, 213, 215, 216)     # both tables of message routines begin so
IOS_SEGMENTS = ((0xfffffe0007004000, 0, 0x8000), (0xfffffe000700c000, 0x8000, 0xe0c000), (0xfffffe0007e18000, 0xe14000, 0x6a0000),
                (0xfffffe0008504000, 0x1500000, 0x2f78000), (0xfffffe000b6ec000, 0x46e8000, 0x304000))
u16 = lambda d, o, n=1: struct.unpack_from(f'<{n}H', d, o)


def parse(d, at):
    """Header, five tables of strings, one row per profile (name, flags, base, 0, a rule for each operation), the rules, the strings."""
    counts = dict(rules=u16(d, at+2)[0], operations=d[at+4], profiles=u16(d, at+0xa)[0])
    tables = 0x10+2*(u16(d, at+0xc)[0]+d[at+5]+d[at+6]+d[at+7]+d[at+8]+u16(d, at+0xe)[0]); row = 8+2*counts['operations']
    rules = (tables+row*counts['profiles']+7) & ~7
    return dict(counts, tables=tables, row=row, rules_at=rules, strings_at=rules+8*counts['rules'])


def string(d, at):
    size, = u16(d, at); return bytes(d[at+2:at+2+size]).rstrip(b'\0').decode('latin1')


def c_string(d, at): return d[at:d.find(b'\0', at)].decode('latin1')


def mac_offset(d, address):
    at = 32
    for _ in range(struct.unpack_from('<I', d, 16)[0]):
        kind, size = struct.unpack_from('<II', d, at)
        if kind == 0x19:
            start, _, offset, length = struct.unpack_from('<QQQQ', d, at+24)
            if start <= address < start+length: return offset+address-start
        at += size
    raise ValueError(hex(address))


def ios_operations(d):
    offset = lambda a: next((o+a-v for v, o, n in IOS_SEGMENTS if v <= a < v+n), None)
    second = d.find(b'\0appleevent-send\0')+1; address = next(v+second-o for v, o, n in IOS_SEGMENTS if o <= second < o+n)
    key = struct.pack('<I', address-IOS_BASE & 0x3fffffff); at = d.find(key)
    while at >= 0:
        if at % 8 == 0:
            places = [offset(IOS_BASE+(struct.unpack_from('<Q', d, at-8+8*i)[0] & 0x3fffffff)) for i in range(204)]
            if None not in places:
                names = [c_string(d, p) for p in places]
                if names[0] == 'default' and names[203] == 'process-exec-update-label': return names
        at = d.find(key, at+1)
    sys.exit('the iOS kernel: no list of sandbox operations')


def routines(d, at):
    out = []
    while len(out) < 700:
        value, = struct.unpack_from('<I', d, at+4*len(out))
        if not 0 < value < 1 << 24: break
        out.append(value)
    return out


def convert(ios, mac):
    a, m = parse(ios, IOS), parse(mac, MAC)
    mac_names = [c_string(mac, mac_offset(mac, struct.unpack_from('<Q', mac, mac_offset(mac, MAC_OPERATIONS)+8*i)[0] & 0x3fffffff)) for i in range(m['operations'])]
    ios_names = ios_operations(ios); order = [ios_names.index(n) for n in mac_names]
    out = bytearray(ios[IOS:IOS+a['tables']]); out[4] = len(mac_names); row = 8+2*len(mac_names)
    for i in range(a['profiles']):
        r = u16(ios, IOS+a['tables']+a['row']*i, 4+a['operations']); out += struct.pack(f'<{4+len(mac_names)}H', *r[:4], *(r[4+p] for p in order))
    out += bytes(-len(out) % 8); rules = len(out); out += ios[IOS+a['rules_at']:IOS+IOS_BYTES]; strings = rules+8*a['rules']

    # A name may only be there once. iOS's get their own, also where another profile extends them.
    taken = {string(mac, MAC+m['strings_at']+8*u16(mac, MAC+m['tables']+m['row']*i)[0]) for i in range(m['profiles'])}; renamed = {}
    for i in range(a['profiles']):
        at = a['tables']+row*i; name = string(out, strings+8*u16(out, at)[0])
        if name in taken:
            out += bytes(-(len(out)-strings) % 8); renamed[name] = (len(out)-strings)//8; text = b'ios.'+name.encode()+b'\0'; out += struct.pack('<H', len(text))+text
    for i in range(a['profiles']):
        at = a['tables']+row*i; name, flags, base = u16(out, at, 3); name = string(out, strings+8*name)
        if name in renamed: struct.pack_into('<H', out, at, renamed[name])
        if flags & 4 and string(out, strings+8*base) in renamed: struct.pack_into('<H', out, at+4, renamed[string(out, strings+8*base)])

    # Rules about message routines name them by their place in a table: iOS's place -> macOS's place
    mac_table, ios_table = (routines(d, d.find(ROUTINES)) for d in (mac, ios))
    place = {v: i for i, v in enumerate(mac_table)}; done = set()
    for at in range(rules, strings, 8):
        kind, test, value = struct.unpack_from('<BBH', out, at)
        if kind or test & 0x7f != 0x4c: continue
        if not test & 0x80: struct.pack_into('<H', out, at+2, place.get(ios_table[value], 0x7fff)); continue
        if value in done: continue
        done.add(value); where = strings+8*value; size, = u16(out, where+2); bits = bytes(out[where+4:where+4+size]); new = bytearray(size)
        for k in range(8*size):
            if bits[k//8] >> k % 8 & 1: p = place[ios_table[k]]; new[p//8] |= 1 << p % 8
        out[where+4:where+4+size] = new
    return bytes(out)


def build(kernelcache, extension, output, expected):
    fat = extension.read_bytes(); slices = [struct.unpack_from('>5I', fat, 8+20*i) for i in range(struct.unpack_from('>I', fat, 4)[0])]
    at, size = next((o, n) for cpu, _, o, n, _ in slices if cpu == 0x100000c)
    result = convert(kernelcache.read_bytes(), fat[at:at+size])
    if hashlib.sha256(result).hexdigest() != expected: sys.exit('the sandbox profiles are not the expected ones')
    output.write_bytes(result)
