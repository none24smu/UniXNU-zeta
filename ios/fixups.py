#!/usr/bin/env python3
"""The compatibility table the kernel applies as it pages iOS code in: "file name, offset, old bytes, new bytes".

fixups.tar.xz holds the places and the new bytes. The old bytes, which are Apple's, are read from your own IPSW, and the
finished table is checked against the SHA-256 in image/pins.json.
"""
import hashlib, io, json, sys, tarfile
from pathlib import Path

import numpy as np


def build(archive, main, caches, output, expected):
    """main: the mounted system volume; caches: folder with the converted shared cache files."""
    with tarfile.open(archive) as tar: parts = {m.name: tar.extractfile(m).read() for m in tar}
    index = json.loads(parts['index.json']); offsets = np.frombuffer(parts['offsets'], '<u4'); sizes = np.frombuffer(parts['sizes'], 'u1')
    after = parts['after'].hex(); at = text = 0; table = []
    for name, path, count in index:
        place = np.cumsum(offsets[at:at+count], dtype=np.uint32).tolist(); size = sizes[at:at+count].tolist(); at += count
        source = np.memmap(main/path if path else caches/name, dtype='u1', mode='r')
        for o, n in zip(place, size):
            table.append(f'{name},{o:x},{source[o:o+n].tobytes().hex()},{after[text:text+2*n]}\0'); text += 2*n
    data = ''.join(table).encode()
    if hashlib.sha256(data).hexdigest() != expected: sys.exit('the compatibility table is not the expected one')
    output.write_bytes(data)


def record(table, paths, archive):
    """Maintainer only: make fixups.tar.xz from a finished table. paths: {file name: path on the system volume}."""
    index = []; offsets = []; sizes = bytearray(); after = bytearray(); last = 0
    for line in table[:-1].split(b'\0'):
        name, offset, old, new = line.decode().split(','); offset = int(offset, 16)
        if not index or index[-1][0] != name: index.append([name, None if name.startswith('dyld_shared_cache') else paths[name], 0]); last = 0
        if offset < last or len(old) != len(new): raise SystemExit(f'{name}: records out of order')
        index[-1][2] += 1; offsets.append(offset-last); last = offset; sizes.append(len(new)//2); after += bytes.fromhex(new)
    files = {'index.json': json.dumps(index).encode(), 'offsets': np.array(offsets, '<u4').tobytes(), 'sizes': bytes(sizes), 'after': bytes(after)}
    with tarfile.open(archive, 'w:xz', preset=9) as tar:
        for n, b in files.items(): t = tarfile.TarInfo(n); t.size = len(b); tar.addfile(t, io.BytesIO(b))
