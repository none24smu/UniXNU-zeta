#!/usr/bin/env python3
"""Build the iOS 27 boot image for the Surface Duo 2.

  ./build.py compile           the kernel, graphics plugin and shell (--github: compiled by GitHub in your fork instead)
  ./build.py kdk FILE          unpack Apple's Kernel Debug Kit
  ./build.py sdk FILE          take the iOS and macOS SDKs out of Xcode's .xip
  ./build.py ipsw FILE         take the three system images and Apple's kernel out of the IPSW and decrypt them
  ./build.py ios               the iOS filesystem and data files       -> out/userdata.img, out/phone/
  ./build.py firmware DUMP     the UEFI firmware, with the Qualcomm drivers from your phone's partition dump -> out/uefi.bin
  ./build.py finish            link the KDK extensions into it and seal it     -> out/kernel.macho
  ./build.py image             device tree + trust cache + kernel + firmware   -> out/boot.img
  ./build.py boot              start out/boot.img from RAM; nothing is flashed
  ./build.py log               keep the running phone's USB log open (leave it running in its own terminal)
  ./build.py install           copy out/phone/ to the running phone; needed once
  ./build.py wake              press the power button: turns a dark screen on, and a lit one off

Inputs live in inputs/ (never committed); README.md says where each comes from.
"""
import argparse, gzip, hashlib, json, lzma, os, re, shutil, struct, subprocess, sys, tarfile, tempfile, time, uuid, zipfile, zlib
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from xml.etree import ElementTree

ROOT = Path(__file__).resolve().parent
sys.path[:0] = [str(ROOT/'ios'), str(ROOT/'phone')]
import files, filesystem, fixups, sandbox, usb
IN, OUT, SCRIPTS = ROOT/'inputs', ROOT/'out', ROOT/'scripts'
KERNEL = 'mach.development.bcm2837.unstripped.noctf'
SOURCES = {
    'xnu': ('https://github.com/apple-oss-distributions/xnu.git', 'ac9718fb1af618d5ce8678d0dc6e8a58f252216f'),
    'IOStorageFamily': ('https://github.com/apple-oss-distributions/IOStorageFamily.git', '7edb88fbae296fb7c8ce2f64e115e116e566d51c'),
    'UniXNU': ('https://github.com/none24smu/UniXNU.git', 'b1d4ffce904c3e7b7dcb0a8daa42aecb096f6a1a'),
    'corecrypto': ('https://github.com/ONLYA/corecrypto-2023.git', '11fba65b12d8830630e248dfa8344caf8b065f26'),
    'uefi-zeta': ('https://github.com/none24smu/uefi-zeta.git', '765fbe8d71798f4f4a1721ef2e7e5985aca6e520'),
    'edk2': ('https://github.com/microsoft/mu_basecore.git', 'cfb93724a06ff86ff5ba971413368a7809ee42a5'),
}
# UniXNU pins a NativeMetal commit that its own repository no longer has; the fork keeps it.
os.environ.update(GIT_CONFIG_COUNT='1', GIT_CONFIG_KEY_0='url.https://github.com/none24smu/UniXNU.git.insteadOf',
                  GIT_CONFIG_VALUE_0='https://github.com/UniXNU/NativeMetal.git')
TRUST_CACHES = ('043-78069-414.dmg.aea.trustcache', '043-79240-442.dmg.aea.trustcache', '043-78343-514.dmg.trustcache')
EDK2_PARTS = ['BaseTools/Source/C/BrotliCompress/brotli', 'MdeModulePkg/Library/BrotliCustomDecompressLib/brotli',
              'MdePkg/Library/BaseFdtLib/libfdt', 'MdePkg/Library/MipiSysTLib/mipisyst', 'SecurityPkg/DeviceSecurity/SpdmLib/libspdm']
KEXT_ROOTS = ['com.apple.filesystems.apfs', 'com.apple.driver.AppleMobileFileIntegrity',
              'com.apple.AppleFSCompression.AppleFSCompressionTypeZlib', 'com.apple.filesystems.tmpfs',
              'com.apple.security.sandbox', 'com.apple.iokit.IOMobileGraphicsFamily', 'com.apple.iokit.IOSurface',
              'com.apple.iokit.IOHIDFamily']
BOOT_LIMIT, ARGS_LIMIT, ADT_LIMIT = 128 << 20, 1023, 64 << 20
KERNELCACHE = 'kernelcache.release.v6x-pandia'
APPLE_TREE = 'Firmware/all_flash/DeviceTree.v68ap.im4p'
OS_VOLUME_UUID = 'BB2A2AC6-95A4-4278-81D6-590531DCFABF'


def sha(data): return hashlib.sha256(data).hexdigest()


def run(*command, ok=(0,), log=None):
    result = subprocess.run([str(c) for c in command], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if log: Path(log).write_bytes(result.stdout)
    if result.returncode not in ok:
        sys.exit(f'{Path(str(command[0])).name} {Path(str(command[1])).name} failed ({result.returncode})\n'
                 + result.stdout.decode(errors='replace')[-3000:])
    return result.stdout


def need(path, hint):
    if not path.exists(): sys.exit(f'missing {path.relative_to(ROOT)}: {hint}')
    return path


def source(name):
    url, commit = SOURCES[name]
    path = IN/'src'/name
    if not (path/'.git').exists():
        path.mkdir(parents=True, exist_ok=True)
        run('git', 'init', '-q', path); run('git', '-C', path, 'remote', 'add', 'origin', url)
    head = subprocess.run(['git', '-C', path, 'rev-parse', 'HEAD'], capture_output=True, text=True).stdout.strip()
    if head != commit:
        run('git', '-C', path, 'fetch', '-q', '--depth', '1', 'origin', commit)
        run('git', '-C', path, 'checkout', '-q', '--force', commit)
    return path


def pins(): return json.loads((ROOT/'image/pins.json').read_text())


def compile_(args):
    """Compiles on this computer, with the tools linux/setup.sh builds first. The parts write their logs to out/compile/."""
    if args.github: return compile_on_github(args)
    need(IN/'kdk-path', 'run ./build.py kdk first'); unixnu = source('UniXNU'); logs = OUT/'compile'; logs.mkdir(parents=True, exist_ok=True)
    for name in ('iPhoneOS', 'MacOSX'): need(IN/f'sdk/{name}.sdk/usr/include', 'run ./build.py sdk')
    def step(name, *command):
        print(f'{name}: compiling, see out/compile/{name}.log', flush=True); start = time.time()
        with (logs/f'{name}.log').open('w') as log: code = subprocess.run(['bash', *map(str, command)], stdout=log, stderr=subprocess.STDOUT).returncode
        if code: sys.exit(f'{name}: failed, the end of out/compile/{name}.log says\n'+(logs/f'{name}.log').read_text(errors='replace')[-2000:])
        print(f'{name}: done in {(time.time()-start)/60:.0f} minutes', flush=True)
    with tempfile.TemporaryDirectory(dir=IN) as scratch:
        work = Path(scratch); tools = ROOT/'linux'
        step('tools', tools/'setup.sh'); step('kernel', tools/'kernel.sh', unixnu, work/'kernel'/KERNEL)
        step('shell', tools/'userland.sh', 'shell', work/'shell'); step('graphics', tools/'userland.sh', 'gpu', work/'gpu-userland', unixnu)
        collect(work)


def collect(work):
    """work/kernel, work/shell and work/gpu-userland -> inputs/kernel and inputs/userland"""
    run(sys.executable, ROOT/'phone/package.py', '--shell', work/'shell', '--plugin', work/'gpu-userland', '--output', work/'userland')
    for name in ('kernel', 'userland'): shutil.rmtree(IN/name, ignore_errors=True); (work/name).replace(IN/name)
    print('inputs/kernel and inputs/userland are ready')


def compile_on_github(args):
    """Runs the Kernel and Userland workflows in your fork, waits for them and downloads the results. No binaries are published
    here, because the kernel contains Apple's corecrypto, whose licence lets you build it but not pass it on."""
    gh = lambda *w: run('gh', *w).decode()
    repo = args.repo or json.loads(gh('repo', 'view', '--json', 'nameWithOwner'))['nameWithOwner']
    head = gh('api', f'repos/{repo}/commits/{args.ref}', '--jq', '.sha').strip(); IN.mkdir(exist_ok=True)
    def find(name):
        runs = json.loads(gh('run', 'list', '-R', repo, '-w', f'{name}.yml', '-c', head, '--json', 'databaseId,status,conclusion'))
        return next((str(r['databaseId']) for r in runs if r['status'] != 'completed' or r['conclusion'] == 'success'), None)
    def start(name):
        gh('workflow', 'run', f'{name}.yml', '-R', repo, '-r', args.ref); time.sleep(10)
        while not (ident := find(name)): time.sleep(5)
        return ident
    found = {}
    for name in ('kernel', 'userland'):
        found[name] = find(name) or start(name); print(f'{name}: https://github.com/{repo}/actions/runs/{found[name]}', flush=True)
    tries = dict.fromkeys(found, 1); waiting = set(found)
    while waiting:
        for name in sorted(waiting):
            state = json.loads(gh('api', f'repos/{repo}/actions/runs/{found[name]}/jobs'))['jobs']
            if not state or any(j['status'] != 'completed' for j in state): continue
            if all(j['conclusion'] == 'success' for j in state): waiting.remove(name); print(f'{name}: done', flush=True)
            elif any(j['steps'] and j['conclusion'] != 'success' for j in state): sys.exit(f'{name}: the build failed, see the link above')
            elif tries[name] == 8: sys.exit(f'{name}: GitHub has no free Mac at the moment, try again later')
            else:       # no job ever started: GitHub gives up after 15 minutes without a free Mac
                tries[name] += 1; found[name] = start(name)
                print(f'{name}: GitHub had no free Mac, trying again: https://github.com/{repo}/actions/runs/{found[name]}', flush=True)
        if waiting: time.sleep(60)
    with tempfile.TemporaryDirectory(dir=IN) as scratch:
        work = Path(scratch); gh('run', 'download', found['kernel'], '-R', repo, '-n', 'kernel', '-D', work/'kernel')
        for name in ('gpu-userland', 'shell'): gh('run', 'download', found['userland'], '-R', repo, '-n', name, '-D', work/name)
        collect(work)


def unpack_pbzx(stream, folder, *patterns):
    """The matching files of a pbzx-compressed cpio archive, Apple's package format, into folder."""
    unpack = subprocess.Popen(['cpio', '-idm', '--quiet', *patterns], cwd=folder, stdin=subprocess.PIPE)
    expand = lambda b: lzma.decompress(b) if b[:6] == b'\xfd7zXZ\0' else b
    if stream.read(4) != b'pbzx': sys.exit('not the expected package')
    stream.read(8); more = True
    with ThreadPoolExecutor(8) as pool:
        while more:
            chunks = []
            while len(chunks) < 16 and (more := len(head := stream.read(16)) == 16): chunks.append(stream.read(struct.unpack('>QQ', head)[1]))
            for data in pool.map(expand, chunks): unpack.stdin.write(data)
    unpack.stdin.close()
    if unpack.wait(): sys.exit('unpacking the package failed')


def kdk(args):
    """Kernel_Debug_Kit_26.5.2_build_25F84.dmg: a disk image with a package with a pbzx-compressed cpio archive in it."""
    if (IN/'KDK').exists(): sys.exit('inputs/KDK is already there')
    IN.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=IN) as scratch:
        work = Path(scratch); new = work/'root'; new.mkdir()
        run('7z', 'x', '-y', f'-o{work}', args.file.resolve(), '*/KernelDebugKit.pkg', ok=(0, 1, 2))
        run('7z', 'x', '-y', f'-o{work}', next(work.glob('*/KernelDebugKit.pkg')), 'KDK.pkg/Payload')
        with (work/'KDK.pkg/Payload').open('rb') as f:
            unpack_pbzx(f, new, './System/Library/Extensions/*', './System/Library/Kernels/kernel.development.vmapple')
        new.replace(IN/'KDK')
    (IN/'kdk-path').write_text(f'{args.file.resolve()}\n')
    print('inputs/KDK is ready')


def sdk(args):
    """Xcode's .xip: an xar archive whose member "Content" is a pbzx-compressed cpio archive. Only the two SDKs are taken out."""
    IN.mkdir(exist_ok=True); place = lambda name: f'Xcode.app/Contents/Developer/Platforms/{name}.platform/Developer/SDKs/{name}.sdk'
    with tempfile.TemporaryDirectory(dir=IN) as scratch:
        work = Path(scratch)
        with args.file.open('rb') as f:
            magic, header, _, packed = struct.unpack('>4sHHQ', f.read(16)); f.seek(header)
            if magic != b'xar!': sys.exit(f'{args.file.name} is not a .xip')
            listing = ElementTree.fromstring(zlib.decompress(f.read(packed)))
            at = next(e.findtext('data/offset') for e in listing.iter('file') if e.findtext('name') == 'Content')
            f.seek(header+packed+int(at)); unpack_pbzx(f, work, *(f'*{place(name)}/*' for name in ('iPhoneOS', 'MacOSX')))
        for name in ('iPhoneOS', 'MacOSX'):
            if not (work/place(name)/'usr/include').exists(): sys.exit(f'{args.file.name} holds no {name} SDK')
            target = IN/f'sdk/{name}.sdk'; target.parent.mkdir(exist_ok=True)
            if target.is_symlink(): target.unlink()
            shutil.rmtree(target, ignore_errors=True); (work/place(name)).replace(target)
    print('inputs/sdk is ready')


def ipsw_file():
    note = need(IN/'ipsw-path', 'run ./build.py ipsw FILE'); return Path(note.read_text().strip())


def ipsw(args):
    IN.mkdir(exist_ok=True); path = args.file.resolve(); images = pins()['images']
    with zipfile.ZipFile(path) as archive:
        if images['main'] not in archive.namelist(): sys.exit('this is not iPhone19,4_27.1_24A94425_Restore.ipsw')
        for key, name in images.items():
            target = IN/f'{key}.dmg'
            if target.exists(): continue
            print('extracting', name, flush=True); part = IN/name
            with archive.open(name) as a, part.open('wb') as b: shutil.copyfileobj(a, b, 8 << 20)
            if name.endswith('.aea'):
                # Apple serves the key for each image; the ipsw tool asks for it.
                (IN/'decrypted').mkdir(exist_ok=True); run('ipsw', 'fw', 'aea', part, '-o', IN/'decrypted'); part.unlink(); (IN/'decrypted'/part.stem).replace(target)
            else: part.replace(target)
        # Apple's own kernel holds the sandbox profiles of iOS; nothing else of it is used.
        with tempfile.TemporaryDirectory(dir=IN) as scratch:
            work = Path(scratch); archive.extract(KERNELCACHE, work); run('ipsw', 'kernel', 'dec', work/KERNELCACHE, '-o', work/'out')
            next((work/'out').rglob(KERNELCACHE+'.decompressed')).replace(IN/'kernelcache')
            # The iPhone Duo's device tree: how iOS is to handle its screens' brightness.
            archive.extract(APPLE_TREE, work); run('ipsw', 'img4', 'im4p', 'extract', work/APPLE_TREE, '-o', IN/'apple-device-tree')
    (IN/'ipsw-path').write_text(f'{path}\n')


def ios(args):
    images = {n: need(IN/f'{n}.dmg', 'run ./build.py ipsw FILE') for n in ('main', 'system', 'app')}
    tool = shutil.which('apfs-fuse') or sys.exit('apfs-fuse is not installed, see README.md')
    need(IN/'userland', 'run ./build.py compile'); size = args.userdata_bytes
    if not size:
        reply = fastboot(args.serial, 'getvar', 'partition-size:userdata'); found = re.search(r'userdata:\s*(?:0x)?([0-9a-fA-F]+)', reply)
        if not found: sys.exit('connect the phone in fastboot so its storage size can be read, or pass --userdata-bytes')
        size = int(found[1], 16)
    OUT.mkdir(exist_ok=True); work = OUT/'ios'
    with filesystem.mounted(tool, images, work) as mounts:
        if not (IN/'firmware').is_dir(): print('note: no inputs/firmware, so no battery sensor, Wi-Fi or Bluetooth firmware is included')
        files.prepare(mounts['main'], mounts['system'], IN/'userland', IN/'firmware', OUT/'phone')
        filesystem.build(ROOT/'ios/recipe.tar.xz', images, mounts, work, OUT/'userdata.img', size)
        fixups.build(ROOT/'ios/text-fixups.xz', OUT/'text-fixups.bin', pins()['compatibility_table'])
    print('out/userdata.img and out/phone are ready')


def patched(name, patch, where='.'):
    path = source(name); target = path/where; mark = path/'.git/zeta-patched'
    if where != '.' and not (target/'.git').exists(): run('git', '-C', path, 'submodule', 'update', '-q', '--init', '--depth', '1', where)
    text = (ROOT/'firmware/patches'/patch).read_bytes()
    if not mark.exists() or mark.read_text() != sha(text):
        run('git', '-C', target, 'reset', '-q', '--hard'); run('git', '-C', target, 'clean', '-fdq')
        run('git', '-C', target, 'apply', ROOT/'firmware/patches'/patch); mark.write_text(sha(text))
    return path


def firmware(args):
    unixnu = patched('UniXNU', 'darwinboot.patch', 'drivers/DarwinBoot'); uefi = patched('uefi-zeta', 'uefi-zeta.patch'); edk2 = source('edk2')
    run('git', '-C', edk2, 'submodule', 'update', '-q', '--init', '--depth', '1', *EDK2_PARTS)
    os.environ['UNIXNU_UEFI'] = str(uefi); OUT.mkdir(exist_ok=True)
    run(sys.executable, SCRIPTS/'extract-files.py', args.dump.resolve())
    run(sys.executable, SCRIPTS/'import-zeta-uefi.py')
    log = OUT/'firmware.log'; print('building the firmware, log in out/firmware.log', flush=True)
    with log.open('wb') as f:
        done = subprocess.run(['./unixnu', 'build', 'firmware', '-D', ROOT, '--uefi', uefi, '--edk2', edk2], cwd=unixnu, stdout=f, stderr=subprocess.STDOUT)
    if done.returncode: sys.exit('the firmware build failed, see out/firmware.log')
    built = max(uefi.glob('Build/zetaPkg/*_CLANGPDB/FV/SILICIUM_UEFI.fd'), key=lambda p: p.stat().st_mtime)
    # What the bootloader starts: a small shim and the firmware, compressed, then the phone's own device tree.
    sys.path.insert(0, str(unixnu/'scripts')); from unixnu import bootimg, config
    settings = config.load_toml(uefi/'Resources/Configs/zeta.toml'); volume = built.read_bytes()
    with tempfile.TemporaryDirectory() as scratch:
        shim = bootimg.compile_shim(uefi, settings['uefi_fd']['base'], settings['uefi_fd']['size'],
                                    settings.get('boot_shim', {}).get('requires_kernel_header', True), Path(scratch))
    (OUT/'uefi.bin').write_bytes(gzip.compress(shim+volume, mtime=0)+need(ROOT/'build/zeta/zeta.dtb', 'the device tree step failed').read_bytes())
    print('out/uefi.bin', sha((OUT/'uefi.bin').read_bytes()))


def finish(args):
    native = need(IN/'kernel'/KERNEL, 'run ./build.py compile')
    kdk = need(IN/'KDK', 'the extracted macOS 26.5 KDK, build 25F84')/'System/Library'
    crypto = source('corecrypto')
    ext, vmapple = kdk/'Extensions', kdk/'Kernels/kernel.development.vmapple'
    binary = lambda name: ext/f'{name}.kext/Contents/MacOS/{name}'
    work = OUT/'finish'; shutil.rmtree(work, ignore_errors=True); work.mkdir(parents=True)
    done = OUT/'kernel.macho'; done.unlink(missing_ok=True)
    fat = binary('apfs').read_bytes()
    slices = [struct.unpack_from('>5I', fat, 8+20*i) for i in range(struct.unpack_from('>I', fat, 4)[0])]
    offset, size = next((o, z) for cpu, _, o, z, _ in slices if cpu == 0x100000c)
    apfs = work/'apfs'; apfs.write_bytes(fat[offset:offset+size])
    xnu, storage, unixnu = source('xnu'), source('IOStorageFamily'), source('UniXNU')
    roots = [x for r in KEXT_ROOTS for x in ('--root', r)]
    py = sys.executable
    audits = [
        (['audit-zeta-apfs-closure.py', '--native', native, '--kdk-extensions', ext, '--output', work/'closure.json', *roots], (0,)),
        (['audit-zeta-apfs-vtables.py', '--native', native, '--kdk-kernel', vmapple, '--kdk-storage', binary('IOStorageFamily'),
          '--apfs', apfs, '--output', work/'vtables.json'], (0,)),
        # Exit 3 reports two providers it cannot prove (AppleEffaceableStorage, CoreAnalyticsHub); the phone never uses them.
        (['audit-zeta-apfs-extra-vtables.py', '--native', native, '--xnu-source', xnu, '--storage-source', storage,
          '--output', work/'extra-vtables.json', '--kdk-provider', vmapple, '--kdk-provider', binary('IOStorageFamily'),
          '--kdk-provider', binary('AppleEffaceableStorage'), '--kdk-provider', binary('CoreAnalyticsFamily'),
          '--apfs', apfs, '--apfs', binary('AppleMobileFileIntegrity'), '--apfs', binary('AppleFSCompressionTypeZlib')], (0, 3)),
    ]
    with ThreadPoolExecutor(3) as pool:
        list(pool.map(lambda a: run(py, SCRIPTS/a[0][0], *a[0][1:], ok=a[1], log=work/(a[0][0]+'.log')), audits))
    prelink = work/'prelink'
    run(py, SCRIPTS/'emit-zeta-apfs-prelink.py', '--native', native, '--closure', work/'closure.json', '--vtables', work/'vtables.json',
        '--extra-vtables', work/'extra-vtables.json', '--kdk-extensions', ext, '--xnu-source', xnu, '--storage-source', storage,
        '--crypto-source', crypto, '--output', prelink, log=work/'prelink.log')
    run(py, SCRIPTS/'patch-appleimage4.py', prelink/'kernel.macho', log=work/'appleimage4.log')
    run(py, SCRIPTS/'patch-amfi.py', prelink/'kernel.macho', log=work/'amfi.log')
    run(py, SCRIPTS/'patch-sandbox.py', prelink/'kernel.macho', log=work/'sandbox.log')
    shutil.copyfile(prelink/'kernel.macho', done)
    run(py, unixnu/'scripts/seal-source-crypto-kernel.py', '--static-if-defaults', done, log=work/'seal.log')
    print(f'out/kernel.macho {sha(done.read_bytes())}')


def device_tree(output):
    """This phone's device tree. The chip ID seeds its UUID and Wi-Fi/Bluetooth addresses, so every phone gets its own."""
    seed = IN/'chip-id'
    if not seed.exists():
        seed.write_text(os.urandom(8).hex()+'\n'); seed.chmod(0o600)
    phone = IN/'phone-serial'       # its battery packs' day of making is in there (make-zeta-adt.py); without a phone at hand, another day
    if not phone.exists():
        found = re.search(r'serialno:\s*([0-9A-Z]+)', fastboot(None, 'getvar', 'serialno') if len(subprocess.run(['fastboot', 'devices'],
                          capture_output=True, text=True).stdout.splitlines()) == 1 else '')
        if found: phone.write_text(found[1]+'\n')
    table = need(OUT/'text-fixups.bin', 'run ./build.py ios')
    want = pins()['compatibility_table']
    if sha(table.read_bytes()) != want: sys.exit('out/text-fixups.bin is not the table this build uses, run ./build.py ios')
    profiles = OUT/'sandbox-profiles.bin'
    sandbox.build(need(IN/'kernelcache', 'run ./build.py ipsw FILE'), IN/'KDK/System/Library/Extensions/Sandbox.kext/Contents/MacOS/Sandbox',
                  profiles, pins()['sandbox_profiles'])
    run(sys.executable, SCRIPTS/'make-zeta-ios27-adt.py', '--output', output, '--dram-size', '0x200000000',
        '--owned-memory-size', '0x160000000', '--unique-chip-id', seed.read_text().strip(),
        '--phone-serial', phone.read_text().strip() if phone.exists() else '', '--chip-id', '8160',
        '--root-match-volume-uuid', OS_VOLUME_UUID, '--persistent-data',
        '--trust-cache', '--csr-config', '0x2', '--gpu-firmware', need(IN/'gpu-firmware', 'a660_gmu.bin, a660_sqe.fw, a660_zap.elf'),
        '--ios27-text-fixups', table, '--sandbox-profiles', profiles, '--apple-device-tree', need(IN/'apple-device-tree', 'run ./build.py ipsw FILE'))
    if output.stat().st_size >= ADT_LIMIT: sys.exit('device tree is larger than the firmware reads')


def trust_cache(output):
    """Apple's lists from the IPSW, the hashes of the files this port changes, and any program of yours not listed yet."""
    module = lambda ident, rows: struct.pack('<I16sI', 2, ident, len(rows))+b''.join(rows)
    rows = []
    with zipfile.ZipFile(ipsw_file()) as archive:
        for name in TRUST_CACHES:
            data = archive.read('Firmware/'+name)
            at = next(i for i in range(20, len(data)-24) if data[i:i+4] == b'\2\0\0\0' and i+24+24*struct.unpack_from('<I', data, i+20)[0] == len(data))
            rows += [data[i:i+24] for i in range(at+24, len(data), 24)]
    rows.sort(); ident = lambda rows: uuid.uuid5(uuid.NAMESPACE_URL, 'zeta-trust:'+sha(b''.join(r[:20] for r in rows))).bytes
    modules = [module(ident(rows), rows)]; known = {r[:20] for r in rows}
    for item in json.loads((ROOT/'image/trust.json').read_text()):
        entries = [bytes.fromhex(e) for e in item['entries']]; known |= {e[:20] for e in entries}
        modules.append(module(bytes.fromhex(item['uuid']), entries))
    tree = need(OUT/'phone/manifest.json', 'run ./build.py ios').parent; extra = set()
    for item in json.loads((tree/'manifest.json').read_text()):
        value = files.cdhash((tree/item['path'].lstrip('/')).read_bytes())
        if value and value not in known: extra.add(value); print(f'  trusting {item["path"]} {value.hex()}')
    if extra: extra = [e+bytes([2, 0, 0, 0]) for e in sorted(extra)]; modules.append(module(ident(extra), extra))
    at = 4+4*len(modules); index = b''
    for m in modules: index += struct.pack('<I', at); at += len(m)
    output.write_bytes(struct.pack('<I', len(modules))+index+b''.join(modules))


def image(args):
    macho = need(OUT/'kernel.macho', 'run ./build.py finish')
    firmware = need(OUT/'uefi.bin', 'run ./build.py firmware DUMP').read_bytes()
    tree = OUT/'kernel.macho.adt'; device_tree(tree)
    trust = OUT/'kernel.macho.trustcache'; trust_cache(trust)
    normal = (ROOT/'image/boot-args.txt').read_text().split()
    # The kernel stops on a phone that lacks the files install copies. These two images leave out the options that need them.
    fresh = [a for a in normal if a.split('=')[0] not in ('ios27-owner-runtime', 'zeta-air-probe')]
    for name, words in (('install-1.img', fresh), ('install-2.img', fresh+['ios27-owner-runtime=1']), ('boot.img', normal)):
        assemble(name, ' '.join(words), macho, firmware, tree, trust)


def assemble(name, boot_args, macho, firmware, tree, trust):
    if len(boot_args) > ARGS_LIMIT: sys.exit(f'boot arguments are {len(boot_args)} bytes, the limit is {ARGS_LIMIT}')
    toml = OUT/'unixnu.toml'; toml.write_text((ROOT/'image/unixnu.toml.in').read_text().replace('@ARGS@', boot_args))
    members = {'Payloads/kernel.macho': macho, 'Payloads/kernel.macho.adt': tree,
               'Payloads/kernel.macho.trustcache': trust, 'unixnu.toml': toml}
    payload = OUT/'payload.img'; payload.unlink(missing_ok=True)
    os.environ.update(SOURCE_DATE_EPOCH='1766102400', TZ='UTC')
    with payload.open('wb') as f: f.truncate(124 << 20)
    run('mformat', '-i', payload, '-F', '-v', 'ZETAESP', '-N', '27270001', '-T', (124 << 20)//512, '-h', 16, '-s', 63, '::')
    for d in ('EFI', 'EFI/UniXNU', 'EFI/UniXNU/Payloads'): run('mmd', '-i', payload, f'::/{d}')
    for member, path in members.items():
        run('mcopy', '-i', payload, path, f'::/EFI/UniXNU/{member}')
        if run('mcopy', '-n', '-i', payload, f'::/EFI/UniXNU/{member}', '-') != path.read_bytes(): sys.exit(f'{member} did not read back')
    # Android boot image, header version 1
    ramdisk, page = payload.read_bytes(), 4096
    pad = lambda b: b+bytes(-len(b) % page)
    digest = hashlib.sha1()
    for part in (firmware, ramdisk, b'', b''): digest.update(part); digest.update(struct.pack('<I', len(part)))
    header = struct.pack('<8s10I16s512s32s1024sIQI', b'ANDROID!', len(firmware), 0x8000, len(ramdisk), 0x1000000, 0, 0,
                         0x1e00000, page, 1, 0, b'', b'', digest.digest(), b'', 0, 0, 1648)
    result = pad(header)+pad(firmware)+pad(ramdisk)
    if len(result) > BOOT_LIMIT: sys.exit(f'{name} does not fit the 128 MiB boot partition')
    (OUT/name).write_bytes(result)
    print(f'out/{name} {len(result)} bytes {sha(result)}')


def fastboot(serial, *words):
    command = ['fastboot', *(['-s', serial] if serial else []), *words]
    try: return subprocess.run(command, capture_output=True, text=True, timeout=180).stderr
    except subprocess.TimeoutExpired: sys.exit('the phone does not answer; restart it into fastboot (hold power and volume down) and try again')


def boot(args):
    if 'surfaceduo2' not in fastboot(args.serial, 'getvar', 'product'): sys.exit('no Surface Duo 2 in fastboot')
    # A start that fails before iOS runs resets itself into fastboot within about 80 seconds (firmware/patches/uefi-zeta.patch): send it again
    serial = ['-s', args.serial] if args.serial else []; picture = str(need(OUT/'boot.img', 'run ./build.py image'))
    def waiting():
        lines = subprocess.run(['fastboot', 'devices'], capture_output=True, text=True).stdout.splitlines()
        return any(l.split() and (not args.serial or l.split()[0] == args.serial) for l in lines)
    for turn in range(1, 6):
        subprocess.run(['fastboot', *serial, 'boot', picture], check=True); sent = time.time(); time.sleep(12)
        while time.time()-sent < 100 and not waiting(): time.sleep(2)
        if time.time()-sent >= 100: return print('started')
        print(f'start {turn} failed after {time.time()-sent:.0f} s, sending it again', flush=True)
    sys.exit('five starts failed')


def log(args):
    OUT.mkdir(exist_ok=True); old = OUT/'log'
    if old.exists(): old.rename(OUT/time.strftime('log-%Y%m%d-%H%M%S'))
    serial = ['--device-serial', args.serial] if args.serial else []
    os.execv(sys.executable, [sys.executable, str(SCRIPTS/'capture-usb-log.py'), *serial, '--duration', '0', '--keep-running', '--quiet', '--output', str(OUT/'log')])


def install(args):
    tree, capture = need(OUT/'phone', 'run ./build.py ios'), need(OUT/'log', 'run ./build.py log in another terminal')
    serial = ['-s', args.serial] if args.serial else []
    def waiting():
        lines = subprocess.run(['fastboot', 'devices'], capture_output=True, text=True).stdout.splitlines()
        return any(l.split() and (not args.serial or l.split()[0] == args.serial) for l in lines)
    def start(name):
        if 'surfaceduo2' not in fastboot(args.serial, 'getvar', 'product'): sys.exit('no Surface Duo 2 in fastboot')
        (capture/'send').unlink(missing_ok=True); at = (capture/'serial.log').stat().st_size; print('starting', name, flush=True)
        subprocess.run(['fastboot', *serial, 'boot', str(need(OUT/name, 'run ./build.py image'))], check=True, capture_output=True)
        for _ in range(90):
            with (capture/'serial.log').open('rb') as f: f.seek(at); text = f.read()
            if b'OwnerData: stage=4 status=0' in text: return time.sleep(3)
            time.sleep(1)
        sys.exit(f'{name} did not start; hold power and volume down until the phone is in fastboot, then run ./build.py install again')
    def leave():
        (capture/'.restart').write_bytes(b'\0ZETA:REBOOT-BOOTLOADER\n'); (capture/'.restart').rename(capture/'send')
        for _ in range(60):
            if waiting(): return
            time.sleep(1)
        sys.exit('the phone did not return to fastboot; hold power and volume down, then run ./build.py install again')
    if not waiting(): return usb.install(tree, capture)       # iOS is running: only copy what changed
    start('install-1.img'); usb.install(tree, capture, ['/private/var/Library/libobjc-trampolines.dylib']); leave()
    start('install-2.img'); usb.install(tree, capture); usb.settle(capture); leave()
    start('boot.img'); print('installed; iOS now sets itself up, which takes a few minutes this one time')
def wake(args): usb.wake(need(OUT/'log', 'run ./build.py log in another terminal'))


parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
commands = parser.add_subparsers(dest='command', required=True)
for name in ('compile', 'kdk', 'sdk', 'ipsw', 'ios', 'firmware', 'finish', 'image', 'boot', 'log', 'install', 'wake'):
    p = commands.add_parser(name)
    if name == 'compile': p.add_argument('--github', action='store_true'); p.add_argument('--repo', help='with --github; default: the repository this folder was cloned from'); p.add_argument('--ref', default='ios-27.1-24A94425')
    if name in ('kdk', 'sdk', 'ipsw'): p.add_argument('file', type=Path)
    if name == 'firmware': p.add_argument('dump', type=Path, help='folder with xbl_b.img and the other files in proprietary-files.txt')
    if name == 'ios': p.add_argument('--userdata-bytes', type=lambda v: int(v, 0), help='size of the userdata partition, if the phone is not connected')
    if name in ('ios', 'boot', 'log', 'install'): p.add_argument('--serial', help='needed when several phones are connected')
arguments = parser.parse_args()
globals()[{'compile': 'compile_'}.get(arguments.command, arguments.command)](arguments)
