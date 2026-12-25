#!/usr/bin/env python3
"""Maintainer tool: write recipe.tar.xz from a filesystem that works, so that others can rebuild it with filesystem.py."""
import argparse, hashlib, io, json, shutil, struct, tarfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import numpy as np

from filesystem import BLOCK, CACHE, digest

rng = np.random.default_rng(1); KEY = rng.integers(1, 1 << 63, size=512, dtype=np.uint64) | np.uint64(1)


def hashes(path):
    size = Path(path).stat().st_size; step = 16 << 20
    def one(at):
        with open(path, 'rb') as f: f.seek(at); b = f.read(step)
        a = np.frombuffer(b.ljust(-(-len(b)//BLOCK)*BLOCK, b'\0'), dtype='<u8').reshape(-1, 512)
        h = ((a ^ (a >> np.uint64(31)))*KEY).sum(axis=1, dtype=np.uint64); h[h == 0] = 1; h[~a.any(axis=1)] = 0
        return h
    if size <= step: return one(0) if size else np.zeros(0, np.uint64)
    with ThreadPoolExecutor(3) as pool: return np.concatenate(list(pool.map(one, range(0, size, step))))


def stored(work, path, key):
    """hashes(path), kept in work so that a second run does not read the file again. Large files inside a volume are copied out
    first: apfs-fuse decompresses from the start of a file, so only reading front to back is fast."""
    note = work/'hashes'/(hashlib.sha1(key.encode()).hexdigest()+'.npy')
    if note.exists(): return np.load(note)
    if ':' in key and path.stat().st_size > 16 << 20:
        local = work/'files'/hashlib.sha1(key.encode()).hexdigest(); local.parent.mkdir(parents=True, exist_ok=True); shutil.copyfile(path, local)
        found = hashes(local); local.unlink()
    else: found = hashes(path)
    note.parent.mkdir(parents=True, exist_ok=True); part = note.with_suffix('.part')
    with part.open('wb') as f: np.save(f, found)
    part.replace(note); return found


def trees(prefix):
    """The signed lists of block hashes the kernel checks the read-only volumes against. Each has a 544-byte signed header."""
    found = []; window = 256
    with prefix.open('rb') as f:
        for block in range(0, prefix.stat().st_size//BLOCK, 256):
            f.seek(block*BLOCK); head = f.read(544)
            if head[:8] != b'VROOT01\0': continue
            count = struct.unpack_from('<Q', head, 32)[0]
            found.append(dict(block=block, blocks=-(-(544+32*count)//BLOCK), head=head.hex(), window=window, count=count)); window += count
    return found


def anchor(path, store):
    """The anchor image is a header, then pages of the data volume; pages holding file contents are left out as zeroes."""
    data = path.read_bytes(); count, = struct.unpack_from('<I', data, 24); head = 32+16*count; at = head; pieces = []
    with store.open('rb') as f:
        shift = 1+(struct.unpack_from('<Q', f.read(24), 16)[0]+32767)//32768      # its header and bitmap
        for i in range(count):
            start, n = (v//BLOCK for v in struct.unpack_from('<QQ', data, 32+16*i))
            for page in range(start, start+n):
                f.seek((page+shift)*BLOCK); want = data[at:at+BLOCK]; at += BLOCK; copied = f.read(BLOCK) == want
                if not copied and any(want): raise SystemExit('the anchor does not belong to this data store')
                if pieces and pieces[-1][0]+pieces[-1][1] == page and pieces[-1][2] == copied: pieces[-1][1] += 1
                else: pieces.append([page, 1, copied])
    return dict(sha256=hashlib.sha256(data).hexdigest(), header=data[:head].hex(), shift=shift, pieces=pieces)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for n in ('main', 'system', 'app', 'main-mount', 'system-mount', 'cache', 'forks', 'fork-root', 'prefix', 'store', 'anchor', 'output'):
        p.add_argument('--'+n, type=Path, required=True)
    p.add_argument('--work', type=Path, required=True); p.add_argument('--cache-overlay', type=Path); p.add_argument('--reserve', type=int, default=6144 << 20)
    a = p.parse_args(); files = {}
    # shared cache: word rules and one bit per occurrence
    names = sorted(f.name for f in a.cache.iterdir() if f.name.startswith('dyld_shared_cache'))
    pick = lambda n: a.cache_overlay/n if a.cache_overlay and (a.cache_overlay/n).exists() else a.cache/n
    def words(n):
        x, y = np.fromfile(a.system_mount/CACHE/n, '<u4'), np.fromfile(pick(n), '<u4')
        x = x[:struct.unpack('<Q', x[10:12].tobytes())[0]//4]; i = np.flatnonzero(x != y[:len(x)])
        return i, np.unique(x[i].astype(np.uint64) << np.uint64(32) | y[i], return_counts=True)
    with ThreadPoolExecutor(4) as pool: found = list(pool.map(words, names))
    pairs, which = np.unique(np.concatenate([f[1][0] for f in found]), return_inverse=True)
    times = np.bincount(which, weights=np.concatenate([f[1][1] for f in found]))
    # The rule for a word is its most frequent replacement; the few other cases are listed one by one.
    order = np.lexsort((times, pairs >> np.uint64(32))); old = (pairs[order] >> np.uint64(32)).astype('<u4')
    last = np.append(old[1:] != old[:-1], True); old = old[last]; new = pairs[order][last].astype('<u4')
    bitmap = np.zeros(1 << 29, dtype=np.uint8); np.bitwise_or.at(bitmap, old >> 3, (1 << (old & 7)).astype(np.uint8))
    def mask(job):
        n, (i, _) = job; x = np.fromfile(a.system_mount/CACHE/n, '<u4'); x = x[:struct.unpack('<Q', x[10:12].tobytes())[0]//4]
        y = np.fromfile(pick(n), '<u4')
        ruled = lambda w: ((bitmap[w >> 3] >> (w & 7).astype(np.uint8)) & 1).astype(bool)
        spots = np.flatnonzero(ruled(x)); usual = new[np.searchsorted(old, x[i])] == y[i]; hit = np.zeros(len(x), bool); hit[i[usual]] = True; other = i[~usual]
        bits = np.packbits(hit[spots])
        return dict(name=n, bytes=len(y)*4, sha256=digest(pick(n)), mask=len(bits), extra=[[int(k), int(y[k])] for k in other]), bits
    with ThreadPoolExecutor(4) as pool: made = list(pool.map(mask, zip(names, found)))
    del bitmap, found
    files['rules'] = old.tobytes()+new.tobytes(); files['masks'] = b''.join(b.tobytes() for _, b in made)
    # launchd and dyld
    forks = []; forkblobs = []; target_main = json.loads(a.forks.read_text())
    for k, e in enumerate(target_main['files']):
        x = np.frombuffer((a.main_mount/e['path'].lstrip('/')).read_bytes(), '<u4'); y = np.frombuffer((a.fork_root/e['path'].lstrip('/')).read_bytes(), '<u4')
        i = np.flatnonzero(x != y).astype('<u4'); files[f'edits{k}'] = i.tobytes()+y[i].tobytes()
        forks.append(dict(path=e['path'], sha256=e['sha256'], fork_sha256=e['fork_sha256'], fork_bytes=e['fork_bytes'], edits=f'edits{k}',
                          extents=[[x['block'], x['length']] for x in e['extents']], zlib=[[l, s, m] for l, s, m in e['zlib_settings']]))
    from filesystem import patched_fork
    forkblobs = [patched_fork(e, files, a.main) for e in forks]
    # where every block of the installed filesystem comes from
    lists = [('system', a.system_mount, sorted(f for f in a.system_mount.rglob('*') if f.is_file() and not f.is_symlink()
              and not (f.name in names and f.parent == a.system_mount/CACHE))), ('main', a.main_mount, sorted(f for f in (a.main_mount/'private/var').rglob('*') if f.is_file() and not f.is_symlink()))]
    paths = [(v, f, f.relative_to(r)) for v, r, fs in lists for f in fs]
    def retry(item):
        volume, path, relative = item
        for _ in range(5):
            try: return stored(a.work, path, f'{volume}:{relative}') if path.stat().st_size > 1 << 20 else hashes(path)
            except OSError as error: last = error
        raise last
    big = [a.main, a.system, a.app, *(pick(n) for n in names), a.prefix, a.store]
    with ThreadPoolExecutor(6) as pool: parts = list(pool.map(lambda x: stored(a.work, x, str(x).replace(':', '_')), big))
    target = np.concatenate(parts[-2:]); parts = parts[:-2]
    print('big files hashed', flush=True)
    with ThreadPoolExecutor(6) as pool: parts += list(pool.map(retry, paths))
    def blob(b): return np.array([hashes_bytes(b[i:i+BLOCK]) for i in range(0, len(b), BLOCK)], dtype=np.uint64)
    def hashes_bytes(b):
        w = np.frombuffer(b.ljust(BLOCK, b'\0'), '<u8'); h = ((w ^ (w >> np.uint64(31)))*KEY).sum(dtype=np.uint64); return h if w.any() else np.uint64(0)
    hashed = trees(a.prefix); parts += [blob(b) for b in forkblobs]+[target[t['block']:t['block']+t['blocks']] for t in hashed]
    sizes = [len(x) for x in parts]; pool = np.concatenate(parts); order = np.argsort(pool, kind='stable'); ranked = pool[order]
    print('files hashed', flush=True); at = np.searchsorted(ranked, target); at[at == len(ranked)] = 0
    known = ranked[at] == target; best = order[at]; literal = np.flatnonzero((target != 0) & ~known)
    if len(literal) > 6000:
        np.save(a.work/'unmatched.npy', literal)
        raise SystemExit(f'{len(literal)} blocks have no source, listed in unmatched.npy; some IPSW file is not being matched')
    base = len(pool); runs = []; i = 0; total = len(target); prefix_blocks = a.prefix.stat().st_size//BLOCK
    lit = np.full(total, -1, dtype=np.int64); lit[literal] = np.arange(len(literal))
    stop = np.cumsum(sizes); zero = target == 0; edges = np.flatnonzero(np.diff(zero.astype(np.int8)))+1
    while i < total:
        end = prefix_blocks if i < prefix_blocks else total
        if zero[i]:
            k = np.searchsorted(edges, i, side='right'); j = int(edges[k]) if k < len(edges) else total; j = min(j, end); runs.append((0, j-i)); i = j; continue
        if lit[i] >= 0:
            j = i+1
            while j < end and lit[j] >= 0: j += 1
            runs.append((base+int(lit[i])+1, j-i)); i = j; continue
        src = int(best[i]); n = 1; span = 64
        room = min(int(stop[np.searchsorted(stop, src, side='right')])-src, end-i)
        while n < room:
            k = min(span, room-n); same = pool[src+n:src+n+k] == target[i+n:i+n+k]
            if same.all(): n += k; span *= 2
            else: n += int(np.argmin(same)); break
        runs.append((src+1, n)); i += n
    print('runs', len(runs), flush=True)
    # drop files no run uses, then renumber
    starts = np.concatenate([[0], np.cumsum(sizes)]); fixed = 3+len(names); r = np.array(runs, dtype=np.int64)
    which = np.searchsorted(starts, r[:, 0]-1, side='right')-1; used = np.zeros(len(sizes)+1, bool); used[:fixed] = True; used[-1-len(forkblobs)-len(hashed):] = True
    used[which[r[:, 0] > 0]] = True; keep = np.flatnonzero(used); all_sizes = np.array(sizes+[len(literal)])
    newstart = np.concatenate([[0], np.cumsum(all_sizes[keep])]); where = np.full(len(all_sizes), -1); where[keep] = np.arange(len(keep))
    src = r[:, 0]-1; moved = np.where(r[:, 0] > 0, src-starts[which]+newstart[where[which]]+1, 0)
    files['runs'] = np.stack([moved, r[:, 1]]).astype('<u4').tobytes(); files['starts'] = newstart[:-1].astype('<u4').tobytes()
    files['files'] = '\n'.join(f'{paths[k-fixed][0]}:{paths[k-fixed][2]}' for k in keep if fixed <= k < fixed+len(paths)).encode()
    data = bytearray()
    with a.prefix.open('rb') as f, a.store.open('rb') as g:
        for b in literal.tolist():
            h, q = (f, b) if b < prefix_blocks else (g, b-prefix_blocks); h.seek(q*BLOCK); data += h.read(BLOCK)
    files['literal'] = bytes(data)
    with ThreadPoolExecutor(5) as pool2: sums = dict(zip((a.main, a.system, a.app, a.prefix, a.store), pool2.map(digest, (a.main, a.system, a.app, a.prefix, a.store))))
    recipe = dict(ipsw='iPhone19,4 27.1 24A94425', reserve=a.reserve,
                  images={n: dict(sha256=sums[getattr(a, n)], bytes=getattr(a, n).stat().st_size) for n in ('main', 'system', 'app')},
                  regions=[dict(name=n, bytes=q.stat().st_size, sha256=sums[q]) for n, q in (('system volumes', a.prefix), ('data store', a.store))],
                  cache=[m for m, _ in made], forks=forks, trees=hashed, anchor=anchor(a.anchor, a.store))
    files['recipe.json'] = json.dumps(recipe, indent=1).encode()
    with tarfile.open(a.output, 'w:xz', preset=9) as tar:
        for n, b in sorted(files.items()):
            t = tarfile.TarInfo(n); t.size = len(b); tar.addfile(t, io.BytesIO(b))
    print({n: len(b) for n, b in files.items()}, 'runs', len(runs), 'literal blocks', len(literal), 'archive', a.output.stat().st_size)


if __name__ == '__main__': main()
