#!/usr/bin/env python3
"""The files iOS needs on the phone's data volume besides the IPSW's own.

  Apple's files, minimally changed  - from your IPSW, with the byte edits in edits.json (four daemons, one library)
  launchd's job list                - Apple's, plus the three jobs below
  graphics plugin, shell, helper    - open source; built by this repository's workflows, attached to its release
  radio and sensor firmware         - from your own phone's vendor image
"""
import hashlib, json, plistlib, shutil, struct, sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent/'shell'))
from owner_cache_signature import sign_owner_cache

NGPU = 'private/var/ngpu'
JOB = {'Label': 'org.unixnu.zeta.userspace-shell', 'ProgramArguments': ['/System/Library/Extensions/ZetaShellAgent.bundle/ZetaShellAgent'],
       'UserName': 'root', 'RunAtLoad': True, 'KeepAlive': {'SuccessfulExit': False}, 'ThrottleInterval': 5, 'ProcessType': 'Interactive',
       'WorkingDirectory': '/private/var/ngpu/shell', 'StandardOutPath': '/private/var/ngpu/shell/agent.stdout',
       'StandardErrorPath': '/private/var/ngpu/shell/agent.stderr'}
JOB_NAME = 'org.blu-sharky.adrenoprobed.plist'      # the name the kernel's job-cache redirect allows
TOOLS = '/System/Library/Extensions/ZetaShellAgent.bundle/'     # where the kernel shows iOS the addons folder
# iOS decides by the hinge and the way the phone is held which screen it lights and where the dock goes. Until this phone's own
# sensors have drivers, zeta-orient reports it as open flat and held wide. display-control brings buttons and touch to iOS.
def job(name, log, *words):
    return {'Label': 'org.unixnu.zeta.'+name, 'ProgramArguments': [TOOLS+words[0], *words[1:]], 'UserName': 'root', 'RunAtLoad': True,
            'KeepAlive': True, 'ThrottleInterval': 2, 'ProcessType': 'Interactive', 'WorkingDirectory': '/private/var/ngpu/shell',
            'StandardOutPath': f'/private/var/ngpu/shell/{log}', 'StandardErrorPath': f'/private/var/ngpu/shell/{log}'}
MORE_JOBS = [job('sensors', 'sensors.log', 'zeta-orient', '1'), job('input', 'input-bridge.log', 'display-control', 'input-bridge-native', '3600')]


def sha(data): return hashlib.sha256(data).hexdigest()


def cdhash(data):
    """The code directory hash of a Mach-O or a detached signature: what the trust cache lists."""
    blob = data
    if data[:4] == b'\xcf\xfa\xed\xfe':
        at = 32
        for _ in range(struct.unpack_from('<I', data, 16)[0]):
            kind, size = struct.unpack_from('<II', data, at)
            if kind == 0x1d: offset, length = struct.unpack_from('<II', data, at+8); blob = data[offset:offset+length]
            at += size
    if blob[:4] != b'\xfa\xde\x0c\xc0': return None
    best = None
    for i in range(struct.unpack_from('>I', blob, 8)[0]):
        at = struct.unpack_from('>I', blob, 16+8*i)[0]; magic, size = struct.unpack_from('>II', blob, at)
        if magic == 0xfade0c02 and blob[at+37] == 2: best = hashlib.sha256(blob[at:at+size]).digest()[:20]
    return best


def prepare(main, system, userland, firmware, out):
    """main, system: mounted IPSW volumes. Returns the manifest, in installation order."""
    if out.exists(): shutil.rmtree(out)
    manifest = []
    def add(path, data, mode):
        target = out/path; target.parent.mkdir(parents=True, exist_ok=True); target.write_bytes(data); target.chmod(mode)
        manifest.append(dict(path='/'+path, bytes=len(data), sha256=sha(data), mode=f'{mode:04o}'))
    for item in json.loads((HERE/'edits.json').read_text()):
        data = bytearray(({'main': main, 'system': system}[item['volume']]/item['source']).read_bytes())
        if sha(data) != item['original_sha256']: sys.exit(f'{item["source"]}: not the file from iPhone19,4 27.1 (24A94425)')
        for at, value in item['edits']: data[at:at+len(value)//2] = bytes.fromhex(value)
        if sha(data) != item['sha256']: sys.exit(f'{item["source"]}: unexpected result')
        add('private/var/Library/'+Path(item['source']).name, bytes(data), 0o755)
    xpc = main/'System/Library/xpc'; own = plistlib.dumps(JOB)
    cache = plistlib.loads((xpc/'launchd.plist').read_bytes()); cache['LaunchDaemons']['/System/Library/LaunchDaemons/'+JOB_NAME] = plistlib.loads(own)
    for item in MORE_JOBS: cache['LaunchDaemons'][f'/System/Library/LaunchDaemons/{item["Label"]}.plist'] = item
    data = plistlib.dumps(cache, fmt=plistlib.FMT_BINARY, sort_keys=False)
    signature, _ = sign_owner_cache(data, (xpc/'launchd.plist.sig').read_bytes())
    add(f'{NGPU}/xpc/launchd.plist', data, 0o644); add(f'{NGPU}/xpc/launchd.plist.sig', signature, 0o644)
    for name in ('extensions.plist', 'extensions.plist.sig', 'foreground_user_endpoints.plist'):
        add(f'{NGPU}/xpc/{name}', (xpc/name).read_bytes(), 0o644)
    for name in ('ZetaDash', 'ZetaShellAgent', 'zeta-orient', 'display-control'): add(f'{NGPU}/addons/ZetaShellAgent.bundle/{name}', (userland/name).read_bytes(), 0o755)
    add(f'{NGPU}/daemons/{JOB_NAME}', own, 0o644)
    add(f'{NGPU}/shell/display-control', (userland/'display-control').read_bytes(), 0o755)
    bundle = 'NativeAdrenoMetal.bundle'
    for name in ('NativeAdrenoMetal.clients', 'NativeAdrenoMetal.publish'): add(f'{NGPU}/addons/{name}', (userland/name).read_bytes(), 0o644)
    for name, mode in (('NativeAdrenoMetal.sm8350', 0o755), ('libvulkan_freedreno.dylib', 0o644), ('_CodeSignature/CodeResources', 0o644), ('Info.plist', 0o644)):
        add(f'{NGPU}/addons/{bundle}/{name}', (userland/bundle/name).read_bytes(), mode)      # Info.plist last: it activates the bundle
    if firmware.is_dir():
        for item in sorted(firmware.iterdir()): add(f'{NGPU}/firmware/{item.name}', item.read_bytes(), 0o644)
    (out/'manifest.json').write_text(json.dumps(manifest, indent=1)+'\n')
    return manifest
