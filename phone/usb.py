#!/usr/bin/env python3
"""Everything done to a running phone over its USB log port. The log reader (scripts/capture-usb-log.py) must be running."""
import base64, importlib.util, json, plistlib, sys, time
from pathlib import Path

SCRIPTS = Path(__file__).resolve().parents[1]/'scripts'


def module(name):
    spec = importlib.util.spec_from_file_location(name.replace('-', '_'), SCRIPTS/f'{name}.py')
    m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); return m


def same(shell, remote, data):
    """Read the whole file back; a line lost in the log is retried."""
    for at in range(0, len(data), 16384):
        want = data[at:at+16384]
        for _ in range(3):
            status, lines = shell.run(f'get {remote} {at} {len(want)}', quiet=True, timeout=30)
            try: got = b''.join(base64.b64decode(l, validate=True) for l in lines if not l.startswith('bytes '))
            except ValueError: continue
            if status == 0 and got == want: break
        else: return False
    return True


def install(tree, capture, only=None):
    """Copy out/phone to the data volume. Files already there and identical are skipped, so it can be run again."""
    shell = module('zeta-shell').Shell(capture, 15)
    manifest = [m for m in json.loads((tree/'manifest.json').read_text()) if not only or m['path'] in only]; made = set(); left = sum(m['bytes'] for m in manifest)
    for item in manifest:
        remote = item['path']; data = (tree/remote.lstrip('/')).read_bytes(); start = time.time()
        for parent in reversed(Path(remote).parents):
            parent = str(parent)
            if parent.startswith('/private/var/ngpu') and parent not in made:
                if shell.stat(parent) is None and shell.run(f'mkdir {parent}', quiet=True)[0]: sys.exit(f'mkdir {parent} failed')
                made.add(parent)
        there = shell.stat(remote); action = 'kept'
        if not (there and there['size'] == len(data) and same(shell, remote, data)):
            if there: shell.run(f'rm {remote}', quiet=True)
            for at in range(0, len(data), 2048):
                status, lines = shell.run(f'put {remote} {at} '+base64.b64encode(data[at:at+2048]).decode(), quiet=True)
                if status: sys.exit(f'{remote}: {lines}')
            if not same(shell, remote, data): sys.exit(f'{remote}: did not read back')
            action = 'copied'
        shell.run(f'chmod {remote} {item["mode"]}', quiet=True); shell.run(f'chown {remote} 0 0', quiet=True)
        info = shell.stat(remote)
        if not info or info['uid'] != '0' or int(info['mode'], 8) & 0o777 != int(item['mode'], 8): sys.exit(f'{remote}: wrong mode {info}')
        left -= len(data); print(f'{action} {remote} ({len(data)} bytes, {time.time()-start:.0f} s), {left >> 20} MiB left', flush=True)
    if shell.run('sync', quiet=True, timeout=30)[0]: sys.exit('the phone did not write its files to storage')


def settle(capture):
    """The settings and leftovers of the data store that decide what the Home Screen looks like. Done once, before iOS's first full start."""
    shell = module('zeta-shell').Shell(capture, 15); home = '/private/var/mobile/Library'
    remote = f'{home}/Preferences/com.apple.springboard.plist'; there = shell.stat(remote)
    settings = plistlib.loads(shell.get(remote)) if there else {}
    settings['SBHomeScreenShowsSearchButton'] = True   # the search button of the iPhone Duo's side column
    # Older builds had no working power button and no light control, and kept the screen on with these.
    for old in ('SBDontLockEver', 'SBDontDimOrLockOnAC', 'SBDisableAutoDim'): settings.pop(old, None)
    shell.put(plistlib.dumps(settings, fmt=plistlib.FMT_BINARY), remote)
    if not there: shell.run(f'chown {remote} 501 501', quiet=True); shell.run(f'chmod {remote} 0600', quiet=True)
    if plistlib.loads(shell.get(remote)) != settings: sys.exit(f'{remote}: did not read back')
    # Without the migrator's mark iOS installs its own apps, which wait in staged_system_apps. The other three were made under another
    # device identity: what kind of device this is, and where the icons are. iOS makes them again for an iPhone Duo.
    for old in (f'{home}/Preferences/com.apple.migration.plist', f'{home}/SpringBoard/IconState.plist', f'{home}/SpringBoard/DesiredIconState.plist',
                '/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist'):
        if shell.stat(old) is not None and (shell.run(f'rm {old}', quiet=True)[0] or shell.stat(old) is not None): sys.exit(f'could not remove {old}')
    if shell.run('sync', quiet=True, timeout=30)[0]: sys.exit('the phone did not write its files to storage')


def wake(capture):
    """Press the power button: it turns a dark screen on and a lit one off."""
    module('zeta-shell').Shell(capture, 15).run('power')
