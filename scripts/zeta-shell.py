#!/usr/bin/env python3
"""Talk to the kernel command shell (kits/zeta/ZetaShell.c) over the USB log of a running boot.

  zeta-shell.py ps                                   one command, its reply on stdout
  zeta-shell.py                                      interactive
  zeta-shell.py get /private/var/x.plist x.plist     copy a file from the phone
  zeta-shell.py put x.plist /private/var/x.plist     copy a file to the phone (owner and mode are kept if it exists)
  zeta-shell.py plist /private/var/mobile/Library/Preferences/com.apple.springboard.plist
  zeta-shell.py screen now.png                       a picture of the phone's screen
  zeta-shell.py plist-set <path> <key> <json value>  change one top-level key of a plist in place

capture-usb-log.py holds the port exclusively, so commands go through its send file: the newest capture directory under
build/bringup/native-usb (or --capture DIR). Each command is "<id> <text>"; the reply is the "@z<id>|" lines of serial.log
up to "@z<id>.<status>".
"""
import argparse
import base64
import fcntl
import json
import os
import plistlib
import re
import shlex
import struct
import sys
import time
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def newest_capture():
    logs = list(ROOT.glob('build/bringup/native-usb/*/capture/serial.log')) + list(ROOT.glob('build/usb-log/*/serial.log'))
    if not logs:
        raise SystemExit('no capture directory; is capture-usb-log.py running?')
    return max(logs, key=lambda p: p.stat().st_mtime).parent


class Shell:
    def __init__(self, capture, timeout):
        self.capture = Path(capture)
        self.log = self.capture / 'serial.log'
        self.timeout = timeout
        self.next_id = int(time.time() * 1000) % 900000 + 100000

    def run(self, text, quiet=False, timeout=None):
        """Send one command; return (status, lines)."""
        # Every client uses the existing capture; hold the lease through the
        # reply so a live button poll cannot overwrite another send request.
        with (self.capture / '.kernel-shell.lock').open('a') as lease:
            fcntl.flock(lease, fcntl.LOCK_EX)
            return self._run(text, quiet, timeout)

    def _run(self, text, quiet=False, timeout=None):
        ident = self.next_id
        self.next_id += 1
        send = self.capture / 'send'
        deadline = time.monotonic() + 5
        while send.exists():
            if time.monotonic() > deadline:
                raise SystemExit(f'{send} was not taken; is capture-usb-log.py still running for this boot?')
            time.sleep(.02)
        start = self.log.stat().st_size
        staging = self.capture / f'.send-{ident}'
        # A leading newline ends any partial line left in the phone's buffer (bytes echoed while the port was opened).
        staging.write_bytes(f'\n{ident} {text}\n'.encode())
        os.replace(staging, send)
        marker, end = f'@z{ident}|', f'@z{ident}.'
        lines, pending, position = [], b'', start
        deadline = time.monotonic() + (timeout or self.timeout)
        with self.log.open('rb') as log:
            while time.monotonic() < deadline:
                log.seek(position)
                data = log.read()
                if not data:
                    time.sleep(.02)
                    continue
                position += len(data)
                pending += data
                *complete, pending = pending.split(b'\n')
                for raw in complete:
                    line = raw.decode('utf-8', 'replace').rstrip('\r')
                    at = line.find(marker)
                    if at >= 0:
                        lines.append(line[at + len(marker):])
                        if not quiet:
                            print(lines[-1], flush=True)
                        continue
                    at = line.find(end)
                    if at >= 0:
                        status = line[at + len(end):].split()[0] if line[at + len(end):].strip() else '?'
                        return int(status) if status.lstrip('-').isdigit() else status, lines
        raise SystemExit(f'no reply to "{text[:60]}" within {timeout or self.timeout} s (is zeta-shell running? try "echo hi")')

    def run_all(self, texts):
        """Send several commands at once; every one must answer 0."""
        with (self.capture / '.kernel-shell.lock').open('a') as lease:
            fcntl.flock(lease, fcntl.LOCK_EX)
            first, self.next_id = self.next_id, self.next_id + len(texts)
            send, deadline = self.capture / 'send', time.monotonic() + 5
            while send.exists():
                if time.monotonic() > deadline:
                    raise SystemExit(f'{send} was not taken; is capture-usb-log.py still running for this boot?')
                time.sleep(.005)
            position = self.log.stat().st_size
            staging = self.capture / f'.send-{first}'
            staging.write_bytes(b'\n' + b''.join(f'{first + i} {t}\n'.encode() for i, t in enumerate(texts)))
            os.replace(staging, send)
            missing, pending, deadline = set(range(first, self.next_id)), b'', time.monotonic() + self.timeout
            with self.log.open('rb') as log:
                log.seek(position)
                while missing:
                    data = log.read()
                    if not data:
                        if time.monotonic() > deadline:
                            raise SystemExit(f'{len(missing)} of {len(texts)} commands got no reply, the first: {texts[min(missing) - first][:60]}')
                        time.sleep(.005)
                        continue
                    pending += data
                    for m in re.finditer(rb'@z(\d+)\.(-?\d+)\r?\n', pending):
                        if int(m[1]) in missing:
                            missing.discard(int(m[1]))
                            if int(m[2]):
                                raise SystemExit(f'{texts[int(m[1]) - first][:60]}: error {int(m[2])}')
                    pending = pending[-64:]

    def get(self, remote):
        status, lines = self.run(f'get {remote}', quiet=True, timeout=max(self.timeout, 120))
        if status:
            raise SystemExit(f'get {remote}: ' + ' '.join(lines))
        size = int(lines[-1].split()[1]) if lines and lines[-1].startswith('bytes ') else None
        data = b''.join(base64.b64decode(line) for line in lines if not line.startswith('bytes '))
        if size is not None and size != len(data):
            raise SystemExit(f'get {remote}: {len(data)} bytes arrived of {size} (log text was lost)')
        return data

    def stat(self, remote):
        status, lines = self.run(f'stat {remote}', quiet=True)
        if status or not lines:
            return None
        fields = lines[0].split()
        return {'mode': fields[0][1:], 'uid': fields[1], 'gid': fields[2], 'size': int(fields[3])}

    def put(self, data, remote):
        before = self.stat(remote)
        if before and before['size'] > len(data):   # writing never shortens a file: its old end would stay behind the new data
            status, lines = self.run(f'rm {remote}', quiet=True)
            if status:
                raise SystemExit(f'put {remote}: ' + ' '.join(lines))
        # A kernel with a large receive buffer takes many pieces at once: only the last one's reply is awaited, and a lost piece shows
        # as a wrong checksum of the replies' count.
        room = re.search(r'room (\d+)', ' '.join(self.run('uptime', quiet=True)[1])) if len(data) > 8192 else None
        window = int(room[1]) // 4096 if room else 1
        offsets = range(0, max(len(data), 1), 2048)
        for first in range(0, len(offsets) if window > 1 else 0, window):
            self.run_all([f'put {remote} {o} {base64.b64encode(data[o:o + 2048]).decode()}' for o in offsets[first:first + window]])
        for offset in offsets if window == 1 else ():
            chunk = base64.b64encode(data[offset:offset + 2048]).decode()
            status, lines = self.run(f'put {remote} {offset} {chunk}', quiet=True)
            if status:
                raise SystemExit(f'put {remote} at {offset}: ' + ' '.join(lines))
        if before:
            self.run(f'chown {remote} {before["uid"]} {before["gid"]}', quiet=True)
            self.run(f'chmod {remote} 0{before["mode"]}', quiet=True)
        after = self.stat(remote)
        if not after or after['size'] != len(data):
            raise SystemExit(f'put {remote}: size on the phone is {after and after["size"]}, expected {len(data)}')
        return after


    def screen(self):
        """(width, height, RGB bytes) of the screen now, at half its size and in 256 colours."""
        position = self.log.stat().st_size
        status, _ = self.run('screen', quiet=True)
        if status:
            raise SystemExit('this kernel takes no pictures')
        deadline = time.monotonic() + 60
        while time.monotonic() < deadline:
            time.sleep(.5)
            with self.log.open('rb') as log:
                log.seek(position)
                data = log.read().replace(b'\0', b'')
            begin = re.search(rb'zsnap (\d+) begin (\d+) (\d+) (\d+)', data)
            if not begin or not re.search(rb'zsnap %s end' % begin[1], data[begin.end():]):
                continue
            width, height, length = map(int, begin.groups()[1:])
            runs, arrived = bytearray(length), bytearray(length)
            parts = [(int(part[1]), part[2]) for part in re.finditer(rb'zsnap %s (\d+) ([0-9a-f]+)' % begin[1], data[begin.end():])]
            starts = sorted({offset for offset, _ in parts} | {length})
            following = dict(zip(starts, starts[1:]))
            for offset, text in parts:
                # The kernel's log may lose a line's newline; what follows can look like hex, so a part ends where the next one starts.
                size = min(len(text) // 2, following.get(offset, length) - offset)
                if size > 0:
                    runs[offset:offset + size] = bytes.fromhex(text[:2 * size].decode())
                    arrived[offset:offset + size] = b'\1' * size
            if sum(arrived) != length:
                raise SystemExit(f'only {sum(arrived)} of {length} bytes of the picture arrived, try again')
            pixels = b''.join(bytes([v]) * n for n, v in zip(runs[::2], runs[1::2]))
            colour = [bytes([(v >> 5) * 255 // 7, (v >> 2 & 7) * 255 // 7, (v & 3) * 85]) for v in range(256)]
            return width, height, b''.join(colour[v] for v in pixels)
        raise SystemExit('no picture arrived')


def png(width, height, rgb):
    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))
    rows = b''.join(b'\0' + rgb[3 * width * y:3 * width * (y + 1)] for y in range(height))
    return b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 2, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(rows)) + chunk(b'IEND', b'')


def show_plist(data):
    value = plistlib.loads(data)
    print(json.dumps(value, indent=2, default=lambda v: v.hex() if isinstance(v, bytes) else str(v), sort_keys=True))


def dispatch(shell, words):
    if not words:
        return 0
    command = words[0]
    if command == 'get' and len(words) == 3:
        data = shell.get(words[1])
        Path(words[2]).write_bytes(data)
        print(f'{len(data)} bytes -> {words[2]}')
        return 0
    if command == 'put' and len(words) == 3:
        after = shell.put(Path(words[1]).read_bytes(), words[2])
        print(f'{words[2]}: {after}')
        return 0
    if command == 'screen' and len(words) == 2:
        Path(words[1]).write_bytes(png(*shell.screen()))
        print(f'the screen -> {words[1]}')
        return 0
    if command == 'plist' and len(words) == 2:
        show_plist(shell.get(words[1]))
        return 0
    if command == 'plist-set' and len(words) == 4:
        data = shell.get(words[1])
        value = plistlib.loads(data)
        value[words[2]] = json.loads(words[3])
        shell.put(plistlib.dumps(value, fmt=plistlib.FMT_BINARY), words[1])
        print(f'{words[1]}: {words[2]} = {json.dumps(value[words[2]])}')
        return 0
    status, _ = shell.run(' '.join(words))
    if status:
        print(f'(status {status})', file=sys.stderr)
    return 0 if status == 0 else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--capture', help='capture directory (default: the newest one)')
    parser.add_argument('--timeout', type=float, default=30)
    parser.add_argument('words', nargs=argparse.REMAINDER)
    args = parser.parse_args()
    shell = Shell(args.capture or newest_capture(), args.timeout)
    if args.words:
        return dispatch(shell, args.words)
    print(f'zeta shell on {shell.capture} ("help" lists the commands; get/put/plist/plist-set run here)')
    while True:
        try:
            line = input('zeta> ')
        except EOFError:
            return 0
        try:
            dispatch(shell, shlex.split(line))
        except SystemExit as exc:
            print(exc, file=sys.stderr)


if __name__ == '__main__':
    sys.exit(main())
