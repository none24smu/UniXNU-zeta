#!/usr/bin/env python3
"""Rebuild the phone's iOS 27 filesystem from your own copy of the IPSW.

The installed filesystem is Apple's, block for block, except for instruction words this chip cannot run. recipe.tar.xz
says which 4 KiB block comes from where: the decrypted IPSW images, a file inside them, the converted shared cache, or
the small set of blocks that exist nowhere else (filesystem metadata and signatures). It holds no Apple files, so it is
useless without the IPSW. The result is checked against the SHA-256 of the filesystem running on the original phone.
"""
import bisect, contextlib, hashlib, io, json, shutil, struct, subprocess, sys, tarfile, time, zlib
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import numpy as np

BLOCK = 4096
CACHE = 'System/Library/Caches/com.apple.dyld'
SPARSE, RAW, SKIP = 0xed26ff3a, 0xcac1, 0xcac3


def digest(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        while b := f.read(8 << 20): h.update(b)
    return h.hexdigest()


def load(path):
    with tarfile.open(path) as tar: files = {m.name: tar.extractfile(m).read() for m in tar}
    recipe = json.loads(files.pop('recipe.json'))
    return recipe, files


# --- the shared cache ------------------------------------------------------------------------------------------------

def resign(body, old, size):
    """Apple's ad-hoc signature again, over 4 KiB pages instead of 16 KiB ones."""
    _, _, count = struct.unpack_from('>III', old); blobs = []
    for i in range(count):
        slot, at = struct.unpack_from('>II', old, 12+8*i); magic, length = struct.unpack_from('>II', old, at)
        blob = bytearray(old[at:at+length])
        if magic == 0xfade0c02:
            hashes, _, _, _, limit = struct.unpack_from('>5I', blob, 16)
            pages = -(-limit//BLOCK)
            view = memoryview(body)[:limit]
            del blob[hashes:]
            blob += b''.join(hashlib.sha256(view[p*BLOCK:(p+1)*BLOCK]).digest() for p in range(pages))
            struct.pack_into('>I', blob, 4, len(blob)); struct.pack_into('>I', blob, 28, pages); blob[39] = 12
        blobs.append((slot, blob))
    at = 12+8*count; index = b''; data = b''
    for slot, blob in blobs: index += struct.pack('>II', slot, at); data += blob; at += len(blob)
    return (struct.pack('>III', 0xfade0cc0, at, count)+index+data).ljust(size, b'\0')


def convert(entry, source, target, bitmap, old, new, mask):
    """Rewrite one cache file: each listed word has one fixed replacement, and mask says which occurrences change."""
    raw = np.fromfile(source, dtype='<u4'); at, size = struct.unpack('<QQ', raw[10:14].tobytes())
    body = raw[:at//4].copy(); spots = np.flatnonzero((bitmap[body >> 3] >> (body & 7).astype(np.uint8)) & 1)
    spots = spots[np.unpackbits(mask, count=len(spots)).astype(bool)]
    body[spots] = new[np.searchsorted(old, body[spots])]
    for position, word in entry['extra']: body[position] = word
    signature = resign(body.tobytes(), raw[at//4:(at+size)//4].tobytes(), entry['bytes']-at)
    with open(target, 'wb') as f: f.write(body.tobytes()); f.write(signature)
    if digest(target) != entry['sha256']: sys.exit(f'{entry["name"]}: the converted cache is not the expected one')


def caches(recipe, files, system, work):
    rules = np.frombuffer(files['rules'], dtype='<u4').reshape(2, -1); old, new = rules
    bitmap = np.zeros(1 << 29, dtype=np.uint8); np.bitwise_or.at(bitmap, old >> 3, (1 << (old & 7)).astype(np.uint8))
    masks = np.frombuffer(files['masks'], dtype=np.uint8); jobs, at = [], 0
    for entry in recipe['cache']:
        target = work/entry['name']
        if not (target.exists() and target.stat().st_size == entry['bytes'] and digest(target) == entry['sha256']):
            jobs.append((entry, system/CACHE/entry['name'], target, bitmap, old, new, masks[at:at+entry['mask']]))
        at += entry['mask']
    with ThreadPoolExecutor(4) as pool: list(pool.map(lambda j: convert(*j), jobs))
    return [work/entry['name'] for entry in recipe['cache']]


# --- launchd and dyld, stored compressed inside the main volume --------------------------------------------------------

def patched_fork(entry, files, main):
    """Decompress, change the listed words, compress again to exactly the same length."""
    with open(main, 'rb') as f:
        fork = b''
        for block, length in entry['extents']: f.seek(block*BLOCK); fork += f.read(length)
    tail = fork[entry['fork_bytes']:]; fork = fork[:entry['fork_bytes']]
    start, end, _, _ = struct.unpack_from('>4I', fork); base = start+4; count, = struct.unpack_from('<I', fork, base)
    plain = b''
    for i in range(count):
        at, size = struct.unpack_from('<II', fork, base+4+8*i); chunk = fork[base+at:base+at+size]
        plain += chunk[1:] if chunk[0] == 0xff else zlib.decompress(chunk)
    words = np.frombuffer(plain, dtype='<u4').copy(); edits = np.frombuffer(files[entry['edits']], dtype='<u4').reshape(2, -1)
    words[edits[0]] = edits[1]; plain = words.tobytes()
    if hashlib.sha256(plain).hexdigest() != entry['sha256']: sys.exit(f'{entry["path"]}: patched file is not the expected one')
    table, data = struct.pack('<I', count), b''; at = 4+8*count
    for i, (level, strategy, memory) in enumerate(entry['zlib']):
        z = zlib.compressobj(level, zlib.DEFLATED, 15, memory, strategy); chunk = z.compress(plain[i << 16:(i+1) << 16])+z.flush()
        table += struct.pack('<II', at, len(chunk)); at += len(chunk); data += chunk
    result = fork[:base]+table+data+fork[end:]
    if hashlib.sha256(result).hexdigest() != entry['fork_sha256']:
        sys.exit(f'{entry["path"]}: this Python uses a different zlib ({zlib.ZLIB_RUNTIME_VERSION}); use one with the standard zlib')
    return result+tail


# --- putting it together ----------------------------------------------------------------------------------------------

@contextlib.contextmanager
def mounted(tool, images, work):
    """The files inside the two system images, read through apfs-fuse."""
    roots = {}
    try:
        for name in ('main', 'system'):
            where = work/f'mount-{name}'; where.mkdir(parents=True, exist_ok=True)
            if not (where/'root').is_dir(): subprocess.run([str(tool), '-o', 'ro,noexec,nodev,nosuid', str(images[name]), str(where)], check=True)
            roots[name] = where/'root'
        for _ in range(50):
            if all(r.is_dir() for r in roots.values()): break
            time.sleep(.1)
        yield roots
    finally:
        for root in roots.values(): subprocess.run(['fusermount', '-u', str(root.parent)], check=False)


def build(recipe_path, images, mounts, work, output, partition):
    recipe, files = load(recipe_path)
    store = partition-recipe['reserve']-recipe['regions'][1]['bytes']
    if partition % BLOCK or store < recipe['regions'][0]['bytes']+(4 << 20): sys.exit('the userdata partition is too small')
    print('checking the IPSW images', flush=True)
    with ThreadPoolExecutor(3) as pool:
        for name, found in zip(images, pool.map(digest, images.values())):
            if found != recipe['images'][name]['sha256']: sys.exit(f'{name}: not the image from iPhone19,4 27.1 (24A94425)')
    print('converting the shared cache', flush=True)
    converted = caches(recipe, files, mounts['system'], work)
    blobs = [patched_fork(e, files, images['main']) for e in recipe['forks']]
    sources = [images[n] for n in ('main', 'system', 'app')]+converted
    # apfs-fuse decompresses a file from its start, so the few large ones are copied out first and then read in any order.
    for i, line in enumerate(files['files'].decode().splitlines()):
        volume, path = line.split(':', 1); source = mounts[volume]/path
        if source.stat().st_size > 16 << 20:
            local = work/f'large-{i}'
            if not local.exists() or local.stat().st_size != source.stat().st_size: shutil.copyfile(source, local)
            source = local
        sources.append(source)
    sources += blobs+[bytearray(t['blocks']*BLOCK) for t in recipe['trees']]+[files['literal']]
    starts = np.frombuffer(files['starts'], dtype='<u4').tolist(); runs = np.frombuffer(files['runs'], dtype='<u4').reshape(2, -1)
    print('writing', output.name, flush=True)
    anchor = write(recipe, sources, starts, runs, output, partition, store)
    if hashlib.sha256(anchor).hexdigest() != recipe['anchor']['sha256']: sys.exit('the data anchor is not the expected one')
    output.with_name('data-anchor.img').write_bytes(anchor)


def write(recipe, sources, starts, runs, output, partition, store):
    handles = {}
    def read(first, count):
        i = bisect.bisect_right(starts, first)-1; f = sources[i]
        if isinstance(f, (bytes, bytearray)):
            for job in jobs: job.result()
            jobs.clear(); at = (first-starts[i])*BLOCK; return bytes(f[at:at+count*BLOCK]).ljust(count*BLOCK, b'\0')
        if i not in handles:
            if len(handles) > 200: handles.pop(next(iter(handles))).close()
            handles[i] = open(f, 'rb', buffering=0)
        f = handles[i]; f.seek((first-starts[i])*BLOCK); data = bytearray()
        while len(data) < count*BLOCK and (b := f.read(count*BLOCK-len(data))): data += b
        return bytes(data).ljust(count*BLOCK, b'\0')
    # The lists of block hashes the kernel checks the read-only volumes against are computed as those volumes go by.
    trees = [(t['window'], t['window']+t['count'], sources[len(sources)-1-len(recipe['trees'])+k]) for k, t in enumerate(recipe['trees'])]
    for t, (_, _, table) in zip(recipe['trees'], trees): table[:544] = bytes.fromhex(t['head'])
    empty = hashlib.sha256(bytes(BLOCK)).digest(); pool = ThreadPoolExecutor(6); jobs = []
    def leaves(table, at, data): table[at:at+len(data)//128] = b''.join(hashlib.sha256(data[i:i+BLOCK]).digest() for i in range(0, len(data), BLOCK))
    def note(region, at, n, data=None):
        for first, last, table in trees if region is recipe['regions'][0] else ():
            a, b = max(at, first), min(at+n, last)
            if a >= b: continue
            if data is None: table[544+32*(a-first):544+32*(b-first)] = empty*(b-a)
            else:
                if len(jobs) > 48: jobs.pop(0).result()
                jobs.append(pool.submit(leaves, table, 544+32*(a-first), memoryview(data)[(a-at)*BLOCK:(b-at)*BLOCK]))
    # The data anchor: the data volume's own metadata blocks, which the kernel needs before it can reach the flash.
    shift, pieces = recipe['anchor']['shift'], recipe['anchor']['pieces']; saved = {}
    def keep(region, at, data):
        for start, n, copied in pieces if region['name'] == 'data store' else ():
            for page in range(max(start+shift, at), min(start+shift+n, at+len(data)//BLOCK)) if copied else ():
                saved[page-shift] = data[(page-at)*BLOCK:(page-at+1)*BLOCK]
    first, count = (r.tolist() for r in runs); position = 0; chunks = 0; limit = (64 << 20)//BLOCK; zeros = memoryview(bytes(2048*BLOCK))
    temporary = output.with_suffix('.part')
    with temporary.open('wb') as out:
        out.write(bytes(28)); cursor = 0
        for region, offset in zip(recipe['regions'], (0, store)):
            if offset//BLOCK > cursor: out.write(struct.pack('<HHII', SKIP, 0, offset//BLOCK-cursor, 12)); chunks += 1
            h = hashlib.sha256(); left = region['bytes']//BLOCK; cursor = offset//BLOCK+left
            pending = []; size = 0
            def flush():
                nonlocal pending, size, chunks
                if size: out.write(struct.pack('<HHII', RAW, 0, size, 12+size*BLOCK)); out.writelines(pending); chunks += 1
                pending, size = [], 0
            while left:
                src, n = first[position], count[position]; position += 1; left -= n
                at = region['bytes']//BLOCK-left-n
                if src == 0:
                    note(region, at, n)
                    # Not a FILL chunk: the phone's bootloader writes those so slowly that 4 GB of them resets it before the end,
                    # after fastboot has already reported success.
                    while n:
                        k = min(n, 2048); b = zeros[:k*BLOCK]; h.update(b); pending.append(b); size += k; n -= k
                        if size >= limit: flush()
                    continue
                src -= 1
                while n:
                    k = min(n, 2048); b = read(src, k); h.update(b); keep(region, at, b); note(region, at, k, b); at += k; pending.append(b); size += k; src += k; n -= k
                    if size >= limit: flush()
            flush()
            if h.hexdigest() != region['sha256']: sys.exit(f'{region["name"]}: the result is not the expected filesystem')
            print(f'  {region["name"]} matches {region["sha256"][:16]}', flush=True)
        total = partition//BLOCK
        if total > cursor: out.write(struct.pack('<HHII', SKIP, 0, total-cursor, 12)); chunks += 1
        out.seek(0); out.write(struct.pack('<IHHHHIIII', SPARSE, 1, 0, 28, 12, BLOCK, total, chunks, 0))
    for f in handles.values(): f.close()
    temporary.replace(output)
    return bytes.fromhex(recipe['anchor']['header'])+b''.join(saved.get(p, bytes(BLOCK)) if copied else bytes(BLOCK)
                                                              for start, n, copied in pieces for p in range(start, start+n))
