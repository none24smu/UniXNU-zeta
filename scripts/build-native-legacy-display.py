#!/usr/bin/env python3
"""Build the GOP display (kits/zeta/NativeLegacyDisplay.cpp) against the xnu-12377 objects of this tree.

UniXNU-sheng scripts/build-native-legacy-display.py generates an ABI header with the fixed addresses of its iOS 17
kernelcache. zeta binds the prelinked macOS 26 IOMobileGraphicsFamily by name at run time instead, so this only
compiles the driver with the flags of iokit IOPlatformExpert.cpp, from the compile record the first kernel pass
leaves, and archives it for build-xnu-12377.sh (XNU_NATIVE_LEGACY_DISPLAY). The state-only keystore comes along as in
sheng: kits/zeta/KeyStoreProbe.cpp (sheng's) and UniXNU drivers/NativeKeyStoreEvents, whose class registers only when the
probe starts it (its initializer leaves __mod_init_func). So do the CPU frequency vote, kits/zeta/CpuFreqProbe.cpp (sheng's on
the SM8350 windows), the Home input, kits/zeta/HidInputProbe.cpp (the original IOHIDDevice bound by name, like the display),
the second panel's DSI path, kits/zeta/DsiPanel.cpp, the touch digitizer, kits/zeta/TouchProbe.cpp (with UniXNU
drivers/NativeGeniSpi), the Adreno power observation, kits/zeta/GpuPowerProbe.cpp (sheng's, on the stock lahaina facts), and the
command shell on the USB log, kits/zeta/ZetaShell.c and ZetaShellIo.cpp.
"""
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess

ROOT = Path(__file__).resolve().parents[1]
OBJ = ROOT / 'build/xnu-12377.121.6/ios-obj/DEVELOPMENT_ARM64_BCM2837'
SOURCE = ROOT / 'kits/zeta/NativeLegacyDisplay.cpp'
OUT = ROOT / 'build/native-legacy-display'
OUT.mkdir(parents=True, exist_ok=True)
record = json.loads((OBJ / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
destination = OUT / 'NativeLegacyDisplay.o'
command = []
arguments = record['arguments']
index = 0
while index < len(arguments):
    value = arguments[index]
    if value == record['file']:
        command.append(str(SOURCE))
    elif value == '-o':
        command += ['-o', str(destination)]
        index += 1
    elif value in ('-MF', '-MJ', '-MT', '-MQ'):
        index += 1
    elif value == '-Xclang' and arguments[index + 1].startswith('-W'):
        index += 1
    elif value not in ('-MD', '-MMD', '-MP') and not value.startswith('-W'):
        command.append(value)
    index += 1
# xnu's exported headers trip -Wreorder-init-list and friends; the storage build silences the same set.
command += ['-Wall', '-Wextra', '-Wno-unused-parameter', '-Wno-deprecated-declarations', '-Wno-c99-designator',
            '-Wno-reorder-init-list']
(OUT / 'compile-command.json').write_text(json.dumps(command, indent=2) + '\n')


def compile_unit(source, output, name, extra=(), base=None, check=True, cwd=None):
    base = base or command
    unit = [str(source) if part == str(SOURCE) else str(output) if part == str(destination) else part for part in base]
    (OUT / (name + '.command.json')).write_text(json.dumps(dict(
        arguments=unit + list(extra), directory=str(cwd or record['directory']),
        source=str(source), source_sha256=hashlib.sha256(Path(source).read_bytes()).hexdigest()), indent=2) + '\n')
    result = subprocess.run(unit + list(extra), cwd=cwd or record['directory'], capture_output=True, text=True, timeout=300)
    (OUT / (name + '.log')).write_text(result.stdout + result.stderr)
    if result.returncode and check:
        raise SystemExit(result.stdout + result.stderr)
    return result.returncode == 0


# The C units of the UniXNU kits take the flags of bsd kern_exec.c, rewritten the same way.
c_record = json.loads((OBJ / 'bsd/DEVELOPMENT/kern_exec.o.json').read_text().strip().rstrip(','))
c_command, index = [], 0
while index < len(c_record['arguments']):
    value = c_record['arguments'][index]
    if value == c_record['file']:
        c_command.append(str(SOURCE))
    elif value == '-o':
        c_command += ['-o', str(destination)]
        index += 1
    elif value in ('-MF', '-MJ', '-MT', '-MQ'):
        index += 1
    elif value == '-Xclang' and c_record['arguments'][index + 1].startswith('-W'):
        index += 1
    elif value not in ('-MD', '-MMD', '-MP') and not value.startswith('-W') and value != '-include':
        c_command.append(value)
    elif value == '-include':
        index += 1
    index += 1
c_command += ['-Wall', '-Wextra', '-Wno-unused-parameter']


compile_unit(SOURCE, destination, 'NativeLegacyDisplay')
KEYSTORE_PROBE = ROOT / 'kits/zeta/KeyStoreProbe.cpp'
KEY_EVENTS = ROOT / 'drivers/NativeKeyStoreEvents/NativeKeyStoreEvents.cpp'
keystore = OUT / 'KeyStoreProbe.o'
events = OUT / 'NativeKeyStoreEvents.o'
events_late = OUT / 'NativeKeyStoreEvents.late.o'
compile_unit(KEYSTORE_PROBE, keystore, 'KeyStoreProbe')
CPUFREQ_PROBE = ROOT / 'kits/zeta/CpuFreqProbe.cpp'
cpufreq = OUT / 'CpuFreqProbe.o'
compile_unit(CPUFREQ_PROBE, cpufreq, 'CpuFreqProbe')
HID_PROBE = ROOT / 'kits/zeta/HidInputProbe.cpp'
hid = OUT / 'HidInputProbe.o'
compile_unit(HID_PROBE, hid, 'HidInputProbe')
DSI_PANEL = ROOT / 'kits/zeta/DsiPanel.cpp'
dsi = OUT / 'DsiPanel.o'
compile_unit(DSI_PANEL, dsi, 'DsiPanel')
TOUCH_PROBE = ROOT / 'kits/zeta/TouchProbe.cpp'
touch = OUT / 'TouchProbe.o'
compile_unit(TOUCH_PROBE, touch, 'TouchProbe')
GPU_POWER_PROBE = ROOT / 'kits/zeta/GpuPowerProbe.cpp'
gpupower = OUT / 'GpuPowerProbe.o'
# The command shell on the USB log (kits/zeta/ZetaShell.c, a BSD unit: processes, vnodes, sysctls) and its I/O Registry half.
SHELL = ROOT / 'kits/zeta/ZetaShell.c'
SHELL_IO = ROOT / 'kits/zeta/ZetaShellIo.cpp'
shell = OUT / 'ZetaShell.o'
shell_io = OUT / 'ZetaShellIo.o'
# The ADSP bring-up and its battery manager (kits/zeta/ZetaAdsp.c with ZetaAdspPlatform.inc/ZetaAdspLink.inc, ZetaBattery.c: BSD
# units like the shell; ZetaBatteryIo.cpp: the IOPMPowerSource), ported from GuoTailor/mip ci-battery.patch (xnu-12377.121.6). The
# shell's "adsp" command runs it (a weak reference: a kernel without it still links). Diagnostics like the shell: a unit that does not
# compile is left out with its errors in the build log.
ADSP = ROOT / 'kits/zeta/ZetaAdsp.c'
BATTERY = ROOT / 'kits/zeta/ZetaBattery.c'
BATTERY_IO = ROOT / 'kits/zeta/ZetaBatteryIo.cpp'
# kern_exec.c's forced include (the kernel configuration: CONFIG_DTRACE, which the lock headers of sys/proc.h check) goes back
# in for it; the kit units above are built without it.
bsd_prefix = [value for at, value in enumerate(c_record['arguments'][1:]) if c_record['arguments'][at] == '-include']
bsd_prefix = [str(Path(c_record['directory']) / value) if (Path(c_record['directory']) / value).exists() else value for value in bsd_prefix]
print('zeta shell: BSD prefix ' + ' '.join(bsd_prefix))
# Built where kern_exec.c is (its relative -I and the prefix's angled includes of its sibling config headers resolve there).
# The shell is a diagnostic: a unit that does not compile is left out with its errors in the build log, and the kernel (weak
# references) builds without it.
shell_objects = []
for unit, obj, name, extra, base, cwd in (
        (SHELL, shell, 'ZetaShell', ['-I', c_record['directory']] + [part for value in bsd_prefix for part in ('-include', value)],
         c_command, c_record['directory']),
        (SHELL_IO, shell_io, 'ZetaShellIo', [], None, None),
        (ADSP, OUT / 'ZetaAdsp.o', 'ZetaAdsp', ['-I', c_record['directory'], '-I', str(ROOT / 'kits/zeta')] +
         [part for value in bsd_prefix for part in ('-include', value)], c_command, c_record['directory']),
        (BATTERY, OUT / 'ZetaBattery.o', 'ZetaBattery', ['-I', c_record['directory'], '-I', str(ROOT / 'kits/zeta')] +
         [part for value in bsd_prefix for part in ('-include', value)], c_command, c_record['directory']),
        (BATTERY_IO, OUT / 'ZetaBatteryIo.o', 'ZetaBatteryIo', ['-I', str(ROOT / 'kits/zeta')], None, None)):
    if compile_unit(unit, obj, name, extra, base=base, check=False, cwd=cwd):
        shell_objects.append(str(obj))
        print('zeta shell: compiled ' + name)
    else:
        errors = [line for line in (OUT / (name + '.log')).read_text(errors='replace').splitlines() if 'error' in line]
        print('zeta shell: NOT compiled ' + name + ':\n  ' + '\n  '.join(errors))

# ZetaHardware.c starts the ported hardware by boot-arg once the Data volume is up (zeta_shell_start calls it, weakly).
# The QCA6490 Wi-Fi kit (kits/zeta/wifi) is GuoTailor/mip's ci-wifi.patch stack (Mi 11 Pro, SM8350, xnu-12377.121.6): its BSD
# units as mip built them in bsd/dev/star (kern_exec.c's flags, -DZETA_WIFI=1 opens its platform gates, and mip's CI
# -Wno-implicit-function-declaration), hakios.wlan.cpp and zeta_wifi_node.cpp as IOKit units, then scripts/mk-ath11k.sh's
# out/ath11k.o (Linux 7.0.14 ath11k on FreeBSD 15.1 LinuxKPI, HAKIOS_PCIE=1). All or none: the units call each other, and a
# kernel without them still links (ZetaHardware references them weakly). ath11k.o is optional: zeta_wifi_glue.c has weak lx_*.
bsd_extra = ['-I', c_record['directory']] + [part for value in bsd_prefix for part in ('-include', value)]
HARDWARE = ROOT / 'kits/zeta/ZetaHardware.c'
if compile_unit(HARDWARE, OUT / 'ZetaHardware.o', 'ZetaHardware', bsd_extra, base=c_command, check=False, cwd=c_record['directory']):
    shell_objects.append(str(OUT / 'ZetaHardware.o'))
    print('zeta shell: compiled ZetaHardware')
else:
    print('zeta shell: NOT compiled ZetaHardware:\n  ' + '\n  '.join(
        line for line in (OUT / 'ZetaHardware.log').read_text(errors='replace').splitlines() if 'error' in line))
# ZetaUsbLink.c brings the USB link back after the DSP has taken the port over (zeta_shell_start calls it, weakly).
if compile_unit(ROOT / 'kits/zeta/ZetaUsbLink.c', OUT / 'ZetaUsbLink.o', 'ZetaUsbLink', bsd_extra, base=c_command, check=False,
                cwd=c_record['directory']):
    shell_objects.append(str(OUT / 'ZetaUsbLink.o'))
    print('zeta shell: compiled ZetaUsbLink')
else:
    print('zeta shell: NOT compiled ZetaUsbLink:\n  ' + '\n  '.join(
        line for line in (OUT / 'ZetaUsbLink.log').read_text(errors='replace').splitlines() if 'error' in line))
# ZetaWatchdog.c pets the hypervisor's watchdog the firmware started (zeta_shell_start calls it first). Without it the phone resets.
compile_unit(ROOT / 'kits/zeta/ZetaWatchdog.c', OUT / 'ZetaWatchdog.o', 'ZetaWatchdog', bsd_extra, base=c_command, cwd=c_record['directory'])
shell_objects.append(str(OUT / 'ZetaWatchdog.o'))
# ZetaLlcc.c sets up the system cache every part of the chip shares (zeta_shell_start and the GPU's start call it).
compile_unit(ROOT / 'kits/zeta/ZetaLlcc.c', OUT / 'ZetaLlcc.o', 'ZetaLlcc', bsd_extra, base=c_command, cwd=c_record['directory'])
shell_objects.append(str(OUT / 'ZetaLlcc.o'))
# ZetaScm.c makes the calls to TrustZone, one at a time (the audio DSP's and the GPU's start).
compile_unit(ROOT / 'kits/zeta/ZetaScm.c', OUT / 'ZetaScm.o', 'ZetaScm', bsd_extra, base=c_command, cwd=c_record['directory'])
shell_objects.append(str(OUT / 'ZetaScm.o'))
# ZetaProfile.c is the shell's `cpu sample`: what every core runs, with the call stacks.
compile_unit(ROOT / 'kits/zeta/ZetaProfile.c', OUT / 'ZetaProfile.o', 'ZetaProfile', bsd_extra, base=c_command, cwd=c_record['directory'])
shell_objects.append(str(OUT / 'ZetaProfile.o'))
# ZetaPanic.c keeps a panic's message on the flash for the next start, and restarts or turns off the phone (zeta_shell_start).
compile_unit(ROOT / 'kits/zeta/ZetaPanic.c', OUT / 'ZetaPanic.o', 'ZetaPanic', bsd_extra, base=c_command, cwd=c_record['directory'])
shell_objects.append(str(OUT / 'ZetaPanic.o'))
# ZetaSmc.cpp: AppleSMC as iOS's battery and thermal services ask it. ZetaSandbox.c: iOS's sandbox profiles (scripts/patch-sandbox.py connects it).
compile_unit(ROOT / 'kits/zeta/ZetaSmc.cpp', OUT / 'ZetaSmc.o', 'ZetaSmc')
# ZetaPmu.cpp: AppleDialogSPMIPMU, the flags that iOS keeps in an iPhone's power chip.
compile_unit(ROOT / 'kits/zeta/ZetaPmu.cpp', OUT / 'ZetaPmu.o', 'ZetaPmu')
shell_objects.append(str(OUT / 'ZetaPmu.o'))
compile_unit(ROOT / 'kits/zeta/ZetaSandbox.c', OUT / 'ZetaSandbox.o', 'ZetaSandbox', bsd_extra, base=c_command, cwd=c_record['directory'])
# ZetaBacklight.cpp: AppleARMBacklight, through which iOS finds the panels' brightness.
compile_unit(ROOT / 'kits/zeta/ZetaBacklight.cpp', OUT / 'ZetaBacklight.o', 'ZetaBacklight')
shell_objects += [str(OUT / 'ZetaSmc.o'), str(OUT / 'ZetaBacklight.o'), str(OUT / 'ZetaSandbox.o')]
# NetworkStack.cpp lets configd say that the I/O Registry is quiet (zeta_hardware_start calls it). iOS stays at the logo without it.
compile_unit(ROOT / 'kits/zeta/NetworkStack.cpp', OUT / 'NetworkStack.o', 'NetworkStack')
shell_objects.append(str(OUT / 'NetworkStack.o'))
WIFI = ROOT / 'kits/zeta/wifi'
wifi_objects, wifi_ok = [], True
for unit in ('hakios.wifi_pcie.c', 'hakios.radio_pcie.c', 'hakios.lx_pcie.c', 'hakios.qmi.c', 'hakios.sta.c',
             'hakios.apple80211.c', 'hakios.nan.c', 'hakios.net.c', 'zeta_wifi_glue.c', 'hakios.wlan.cpp', 'zeta_wifi_node.cpp',
             *(['zeta_wifi_bench.c'] if (WIFI / 'zeta_wifi_bench.c').is_file() else [])):         # tests only
    name = 'wifi-' + unit.rsplit('.', 1)[0].replace('.', '_')
    obj = OUT / (name + '.o')
    if unit.endswith('.cpp'):
        ok = compile_unit(WIFI / unit, obj, name, ['-I', str(WIFI)], check=False)
    else:
        ok = compile_unit(WIFI / unit, obj, name, bsd_extra + ['-I', str(WIFI), '-DZETA_WIFI=1',
                          '-Wno-implicit-function-declaration'], base=c_command, check=False, cwd=c_record['directory'])
    if ok:
        wifi_objects.append(str(obj))
    else:
        wifi_ok = False
        print('zeta wifi: NOT compiled ' + unit + ':\n  ' + '\n  '.join(
            [line for line in (OUT / (name + '.log')).read_text(errors='replace').splitlines() if 'error' in line]))
if not wifi_ok: raise SystemExit('the Wi-Fi driver does not compile (above)')
if wifi_ok:
    ath11k_build = OUT / 'ath11k-build'
    result = subprocess.run(['bash', str(ROOT / 'scripts/mk-ath11k.sh')], cwd=ROOT, capture_output=True, text=True, timeout=3600,
                            env=dict(os.environ, HAKIOS_PCIE='1', ATH11K_BUILD=str(ath11k_build),
                                     ATH11K_LX=str(WIFI / 'lx'), HAKIOS_SYS=str(WIFI / 'sys')))
    (OUT / 'mk-ath11k.log').write_text(result.stdout + result.stderr)
    if result.returncode == 0 and (ath11k_build / 'out/ath11k.o').is_file():
        wifi_objects.append(str(ath11k_build / 'out/ath11k.o'))
        print('zeta wifi: ath11k.o linked in: ' + result.stdout.strip().splitlines()[-1])
    else:
        raise SystemExit('ath11k.o does not compile:\n' + (result.stdout + result.stderr)[-3000:])
    shell_objects += wifi_objects
    print('zeta wifi: %d objects' % len(wifi_objects))
    # QCA6490 Bluetooth (kits/zeta/bt: ouou12138/hackios-venus venus_bluetooth.c re-pinned to the Duo's SE13, VenusBluetooth.cpp, zeta_bt_glue.c
    # onto the Wi-Fi kit's firmware reader and rail votes, and bt_front.c with Centauri.cpp, the transport iOS 27 expects in an iPhone Duo): only with the Wi-Fi kit, all or none.
    BT = ROOT / 'kits/zeta/bt'
    bt_objects = []
    for unit in ('venus_bluetooth.c', 'bt_front.c', 'zeta_bt_glue.c', 'VenusBluetooth.cpp', 'Centauri.cpp'):
        name = 'bt-' + unit.rsplit('.', 1)[0]
        obj = OUT / (name + '.o')
        if unit.endswith('.cpp'):
            ok = compile_unit(BT / unit, obj, name, ['-I', str(BT)], check=False)
        else:
            ok = compile_unit(BT / unit, obj, name, bsd_extra + ['-I', str(BT), '-Wno-implicit-function-declaration'], base=c_command,
                              check=False, cwd=c_record['directory'])
        if not ok:
            print('zeta bt: NOT compiled ' + unit + ':\n  ' + '\n  '.join(
                [line for line in (OUT / (name + '.log')).read_text(errors='replace').splitlines() if 'error' in line]))
            raise SystemExit('the Bluetooth driver does not compile (above)')
        bt_objects.append(str(obj))
    if bt_objects:
        shell_objects += bt_objects
        print('zeta bt: %d objects' % len(bt_objects))
# The board's patches to the upstream submodules (kits/zeta/<module>-*.patch, in name order) apply to a copy: the submodules
# are not ours to change. NativeAdreno-16k-vm.patch: xnu-12377 keeps 16 KiB VM pages over the 4 KiB granule.
# ArmSmmu4K-fault-slot.patch: the Adreno SMMU's free stream slots fault with non-zero attribute fields.
# NativeAdreno-tbu-alias.patch: a context's stream also routes its gfx_1 TBU alias (the stock iommus mask 0x400).
# NativeAdreno-view-free.patch: the client's view cache (IONewZero, a typed allocation) is freed with IODelete, not IODeleteData:
# xnu-12377's kfree panicked "found in kalloc type zone 'kalloc.type.var4.16384' but being freed to data heap" at the first close.
# NativeAdreno-view-unmap.patch: a client that dies with BOs mapped has its views unmapped and released before releaseAll frees
# the pages (the retained map was dropped unreleased: pmap_assert_free "First PTEP is a User CPU mapping").
# NativeAdreno-scope-fresh.patch: a new connection's scope does not check queue range 0, the render server's, as if it were its own:
# every open while backboardd had work in flight was refused (sb5-v2: the respawned SpringBoard's no-device Vulkan(-3)).
def patched(module, source):
    copy = OUT / (module + '-src')
    shutil.rmtree(copy, ignore_errors=True)
    shutil.copytree(source, copy, ignore=shutil.ignore_patterns('.git'))
    for patch in sorted((ROOT / 'kits/zeta').glob(module + '-*.patch')):
        subprocess.run(['patch', '-p1', '--forward', '-d', str(copy), '-i', str(patch)], check=True)
    return copy


ADRENO_SOURCE = patched('NativeAdreno', ROOT / 'drivers/NativeAdreno')
SMMU_SOURCE = patched('ArmSmmu4K', ROOT / 'kits/ArmSmmu4K')
ADRENO_INCLUDES = ['-I', str(ADRENO_SOURCE), '-I', str(SMMU_SOURCE), '-I', str(ROOT / 'kits/AdrenoPM4'),
                   '-I', str(ROOT / 'kits/AdrenoFirmware')]
compile_unit(GPU_POWER_PROBE, gpupower, 'GpuPowerProbe', ADRENO_INCLUDES)
# sheng scripts/build-native-adreno-kits.py's NativeAdreno and kit sources, of which the archive takes only the objects the GPU
# probe needs, as the linker would from an ordinary archive: the libNativeLegacyDisplay.a objects are force-loaded, and the
# rest of NativeAdreno (the iOS 17 accelerator and its clients) does not belong in this kernel. A unit that does not compile
# for xnu-12377 only matters if the closure needs it.
NM = shutil.which('llvm-nm') or 'llvm-nm'
ADRENO_DIR = OUT / 'adreno'
ADRENO_DIR.mkdir(exist_ok=True)
candidates = [p for p in sorted(ADRENO_SOURCE.glob('NativeAdreno*.cpp'))
              if p.name not in ('NativeAdrenoClient.cpp', 'NativeAdrenoService.cpp', 'NativeAdrenoAccelerator.cpp')]
candidates += sorted(SMMU_SOURCE.glob('ArmSmmu4K*.c'))
candidates += [ROOT / 'kits/AdrenoPM4/AdrenoPM4.c']
# The A660 GMU cold start (modes 7 and 8) over the kit's HFI transport and startup messages.
candidates += [ROOT / 'kits/zeta/ZetaGmu.c', ROOT / 'kits/zeta/ZetaGmuVotes.c']
candidates += [ROOT / 'kits/AdrenoFirmware' / (name + '.c') for name in ('AdrenoFirmware', 'AdrenoHfi', 'AdrenoHfiStartup')]
compiled, failed = {}, []
for source in candidates:
    obj = ADRENO_DIR / (source.stem + ('.kit.o' if source.suffix == '.c' else '.o'))
    if compile_unit(source, obj, 'adreno/' + source.stem, ADRENO_INCLUDES, c_command if source.suffix == '.c' else None, False):
        compiled[source.name] = obj
    else:
        failed.append(source.name)


def symbols(obj, *flags):
    out = subprocess.run([NM, '--just-symbol-name', *flags, str(obj)], capture_output=True, text=True, check=True).stdout
    return set(out.split())


definitions = {}
for name, obj in compiled.items():
    for symbol in symbols(obj, '--defined-only', '--extern-only'):
        definitions.setdefault(symbol, name)
wanted, selected = set(symbols(gpupower, '--undefined-only')), []
while True:
    new = sorted({definitions[s] for s in wanted if s in definitions} - set(selected))
    if not new:
        break
    selected += new
    for name in new:
        wanted |= symbols(compiled[name], '--undefined-only')
if '_NativeAdrenoGmuContextBringup' not in definitions or definitions['_NativeAdrenoGmuContextBringup'] not in selected:
    logs = {name: (OUT / 'adreno' / (Path(name).stem + '.log')).read_text()[-2000:] for name in failed}
    raise SystemExit('NativeAdrenoGmuContextBringup is not available; units that failed to compile: ' + json.dumps(logs, indent=2))
adreno_objects = [compiled[name] for name in selected]
(OUT / 'adreno-closure.json').write_text(json.dumps({'selected': selected, 'not_compiled': failed}, indent=2) + '\n')
# Units that do not compile are only dropped from the closure; their first error goes to the build log, so a missing surface
# (the probe sees a null weak symbol) shows why.
print('native adreno closure: ' + ' '.join(selected))
for name in failed:
    log = (OUT / 'adreno' / (Path(name).stem + '.log')).read_text(errors='replace').splitlines()
    print('native adreno not compiled: ' + name + ': ' + next((line for line in log if 'error:' in line), '(no error line)')[:300])
compile_unit(KEY_EVENTS, events, 'NativeKeyStoreEvents')
# The GPU hand-off presenter (sheng-fb-gpu=1): the display offers its frames to the Metal plugin's GPU copy through it.
# NativeMobileDisplay-span.patch lets the display give it the spanned scanout's geometry (native_gop_presenter_video).
PRESENTER_SOURCE = patched('NativeMobileDisplay', ROOT / 'drivers/NativeMobileDisplay')
presenter = OUT / 'NativeGOPPresenter.o'
compile_unit(PRESENTER_SOURCE / 'NativeGOPPresenter.cpp', presenter, 'NativeGOPPresenter')
subprocess.run([shutil.which('llvm-objcopy') or 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
                '--globalize-symbol=__GLOBAL__sub_I_NativeKeyStoreEvents.cpp', str(events), str(events_late)],
               check=True, timeout=60)
data = destination.read_bytes()
if struct.unpack_from('<4I', data) != (0xfeedfacf, 0x100000c, 0, 1):
    raise SystemExit('NativeLegacyDisplay.o: expected a plain ARM64 Mach-O object')
cursor, deployment = 32, None
for _ in range(struct.unpack_from('<I', data, 16)[0]):
    kind, size = struct.unpack_from('<II', data, cursor)
    if kind == 0x32:
        deployment = struct.unpack_from('<II', data, cursor + 8)
    cursor += size
if deployment != (2, 26 << 16):
    raise SystemExit(f'NativeLegacyDisplay.o: expected an iOS 26 deployment, not {deployment}')
# A kit that did not compile leaves ZetaShell/ZetaHardware's entry points undefined, and the kernel link has no weak imports to
# fall back on, so each missing one gets a stub that says so (the kernel still builds; "hw" and the log show what is absent).
KIT_ENTRIES = {
    'zeta_adsp_shell': ('int', '(int argc, char **argv)', '(void)argc; (void)argv; printf("adsp: ZetaAdsp is not in this kernel\\n"); return 45;'),
    'hakios_net_init': ('void', '(void)', ''),
    'hakiospcie_wifi_init': ('void', '(void)', 'printf("zeta-hw: the Wi-Fi kit is not in this kernel\\n");'),
    'hakiospcie_wifi_init_early': ('void', '(void)', ''),
    'zeta_wifi_firmware_present': ('_Bool', '(void)', 'printf("zeta-hw: the Wi-Fi kit is not in this kernel\\n"); return 0;'),
    'zeta_wifi_publish_wlan_node': ('void', '(void)', ''),
    'venus_bluetooth_init': ('void', '(void)', 'printf("zeta-hw: the Bluetooth kit is not in this kernel\\n");'),
}
defined = set()
for obj in shell_objects:
    listing = subprocess.run(['xcrun', 'nm', '-gU', obj], capture_output=True, text=True, timeout=60).stdout
    defined |= {line.split()[-1] for line in listing.splitlines() if line.strip()}
missing_entries = [name for name in KIT_ENTRIES if '_' + name not in defined]
if missing_entries:
    stub = OUT / 'ZetaKitStubs.c'
    stub.write_text('extern int printf(const char *, ...);\n' + ''.join(
        '%s %s%s { %s }\n' % (KIT_ENTRIES[name][0], name, KIT_ENTRIES[name][1], KIT_ENTRIES[name][2]) for name in missing_entries))
    if compile_unit(stub, OUT / 'ZetaKitStubs.o', 'ZetaKitStubs', bsd_extra, base=c_command, check=False, cwd=c_record['directory']):
        shell_objects.append(str(OUT / 'ZetaKitStubs.o'))
        print('zeta kits: stubbed ' + ' '.join(missing_entries))
    else:
        print('zeta kits: NOT compiled ZetaKitStubs:\n  ' + (OUT / 'ZetaKitStubs.log').read_text(errors='replace')[-2000:])
archive = OUT / 'libNativeLegacyDisplay.a'
archive.unlink(missing_ok=True)
subprocess.run(['xcrun', 'ar', 'rcs', str(archive), str(destination), str(keystore), str(cpufreq), str(hid), str(dsi), str(touch), str(gpupower), str(presenter), *shell_objects, *map(str, adreno_objects), str(events_late)],
               check=True, timeout=30)
(OUT / 'build-report.json').write_text(json.dumps({
    'source_sha256': hashlib.sha256(SOURCE.read_bytes()).hexdigest(),
    'probe_sources': {path.name: hashlib.sha256(path.read_bytes()).hexdigest()
                      for path in (KEYSTORE_PROBE, KEY_EVENTS, CPUFREQ_PROBE, HID_PROBE, DSI_PANEL, TOUCH_PROBE, GPU_POWER_PROBE, SHELL, SHELL_IO,
                                   PRESENTER_SOURCE / 'NativeGOPPresenter.cpp')},
    'archive_sha256': hashlib.sha256(archive.read_bytes()).hexdigest(),
    'hardware_execution': False,
}, indent=2) + '\n')
print('native legacy display: compiled against XNU 12377, ARM64/iOS 26 object verified')
