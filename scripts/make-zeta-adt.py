#!/usr/bin/env python3
"""Generate the zeta Apple-format device tree (ADT) for the first boot.

The structure is the one the generic drivers and the source XNU boot converged on (QEMU fixture and sheng):
/chosen with the NVRAM proxy and the DarwinBoot placeholders, /cpus, /psci, /defaults, /options, /product,
/buttons and /arm-io with the GICv3. The hardware values are zeta's own:

  - GICv3 distributor 0x17a00000/0x10000, redistributors 0x17a60000/0x100000, stride 0x20000 (stock
    Lahaina V2.1 tree /soc/interrupt-controller@17a00000), under an arm-io window at 0x17000000;
  - eight cores numbered 0x000..0x700 in Affinity1 (stock /cpus); the phone reports MPIDR 0x81000000 for
    the boot CPU (MT set, core in Aff1), so its reg is 0;
  - timebase 19200000 Hz: stock timer clock-frequency 0x124f800, and CNTFRQ_EL0 read on the phone;
  - DRAM 0x80000000..0x280000000: ABL's /memory on the phone is 0x80000000+0x39700000,
    0xb9d00000+0x1e00000 and 0xc0000000+0x1c0000000 (8117 MiB), all inside that 8 GiB range, with every
    MMIO window below it. XNU uses dram-base/dram-size only for is_dram_addr() (I/O mapping attributes).
The probe that read the phone is uefi-zeta zetaPkg/Application/ZetaMemInfo; zetaPkg/PORTING.md has the
readings.

Identity profiles come from the iPhone18,2/V54 23F84 and iPhone19,4/V68 24A94425
IPSW device trees. The normal entry point retains V54 for existing builds; the
experimental iOS 27 board uses make-zeta-ios27-adt.py and defaults to V68.
Root compatible and /product model describe the real Qualcomm board. Selecting
an identity does not implement that Apple device's CPU or GPU capabilities.
"""
import argparse
import hashlib
import os
import struct
import time
import subprocess
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parents[1]
# Run from the build tree, the device repository is the one "unixnu tree" linked .cache/firmware to.
ROOT = (HERE / '.cache/firmware').resolve().parents[1] if (HERE / '.cache/firmware').is_symlink() else HERE
DTB = ROOT / 'build/zeta/zeta.dtb'

DRAM_BASE = 0x80000000
DRAM_SIZE = 0x200000000          # 0x80000000..0x280000000, see above
ARMIO_BASE = 0x17000000          # APSS block containing the GIC
ARMIO_SIZE = 0x08000000
GIC_DIST = 0x17a00000
GIC_DIST_SIZE = 0x10000
GIC_REDIST = 0x17a60000
GIC_REDIST_SIZE = 0x100000
GIC_REDIST_STRIDE = 0x20000
TIMEBASE = 19200000
CPU_REGS = (0x000, 0x100, 0x200, 0x300, 0x400, 0x500, 0x600, 0x700)

# zeta's own strings: stock "Surface Duo2 MP" overlay.
BOARD_COMPATIBLE = b'qcom,lahaina-mtp\0qcom,lahaina\0'
BOARD_MODEL = b'Surface Duo2 MP\0'
CPU_COMPATIBLE = b'qcom,kryo\0'
# xnu-12377 prng_random.c requests 4 * SHA512_DIGEST_LENGTH bytes on ARM64.
# A shorter seed is fatal on the first early_random() call in arm_vm_init.
BOOTLOADER_ENTROPY_BYTES = 256

# iPhone18,2 identity, from DeviceTree.v54ap.im4p of 23F84.
MODEL = b'iPhone18,2\0'
TARGET_TYPE = b'V54\0'
PRODUCT = [
    ('product-name', b'iPhone 17 Pro Max\0'),
    ('product-description', b'iPhone 17 Pro Max\0'),
    ('artwork-device-idiom', b'phone\0'),
    ('artwork-device-subtype', struct.pack('<I', 2868)),
    ('artwork-scale-factor', struct.pack('<I', 3)),
    ('artwork-display-gamut', b'P3\0'),
    ('artwork-dynamic-displaymode', b'0\0'),
    ('compatible-device-fallback', b'iPhone17,2\0'),
    ('sub-product-type', b'iPhone18,2\0'),
    ('thin-bezel', struct.pack('<I', 1)),
    ('oled-display', struct.pack('<I', 1)),
    ('partition-style', b'iOS\0'),
    ('app-macho-architecture', b'arm64e\0'),
]

# What Apple's own iPhone Duo tree (DeviceTree.v68ap, 24A94425) says about the product. iOS recognises the model by product-id; every
# "is this an iPhone Duo" question is answered by it. Chips and radios this phone does not have are left out.
u32 = lambda value: struct.pack('<I', value)
BOOT_FIRMWARE = b'mBoot-20457.12.1'      # the version in Firmware/all_flash/iBoot.v68.RELEASE.im4p
BOOT_MANIFEST_HASH = hashlib.sha384(b'iPhone19,4 27.1 24A94425').digest()
DUO_PRODUCT = [
    ('RF-exposure-separation-distance', u32(5)),
    ('activation-protocol-version', u32(2)),
    ('allow-32bit-apps', u32(1)),
    ('assistant', u32(1)),
    ('bluetooth-le', u32(1)),
    ('bluetooth-lea2', u32(1)),
    ('builtin-mics', u32(4)),
    ('camera-button-location', bytes.fromhex('74c60b00d221110069400b00d09b02001027000001000000')),
    ('car-integration', u32(1)),
    ('carplay-2', u32(1)),
    ('chrome-identifier', b'com.apple.dt.devicekit.chrome.phone15\x00'),
    ('collision-sos', b''),
    ('compatible-app-variant', b'0\x00'),
    ('device-color-policy', u32(0)),
    ('device-perf-memory-class', u32(12)),
    ('dictation', u32(1)),
    ('display-corner-radius', bytes.fromhex('3b00000001000000')),
    ('display-mirroring', u32(1)),
    ('display-workgroup-interval', u32(1)),
    ('ephemeral-data-mode', u32(0)),
    ('external-hdr', b''),
    ('fdr-product-type', b'iPhone19,4\x00'),
    ('find-my', u32(1)),
    ('framebuffer-identifier', b'1C896A2B-F0D7-405C-8D0F-66E4B80AD044\x00'),
    ('front-cam-offset-from-center', bytes.fromhex('c5050100ad1c000075150000e803000000000000')),
    ('front-cam-rotation-isp', u32(180)),
    ('graphics-featureset-class', b'APPLE11\x00'),
    ('graphics-featureset-fallbacks', b'APPLE10:APPLE9:APPLE8:APPLE7:APPLE6:APPLE5:APPLE4:APPLE3:APPLE3v1:APPLE2:APPLE1:GLES2,0\x00'),
    ('has-boot-chime', u32(1)),
    ('hearingaid-audio-equalization', u32(1)),
    ('hearingaid-low-energy-audio', u32(1)),
    ('hid-workgroup-interval', u32(1)),
    ('high-bandwidth-radio', u32(1)),
    ('hme-in-arkit', u32(1)),
    ('hme-refresh-rate', u32(85)),
    ('iap2-protocol-supported', u32(1)),
    ('island-notch-location', u32(144)),
    ('itunes-min-ver', u32(721408)),
    ('large-format-phone', u32(1)),
    ('location-reminders', u32(1)),
    ('lockdown-certtype', u32(1)),
    ('mobiledevice-min-ver', b'1853\x00'),
    ('offline-dictation', u32(1)),
    ('oled-display', u32(1)),
    ('personal-hotspot', u32(1)),
    ('product-id', bytes.fromhex('ab9bcb06823dfb24f5f48b41b5a7c41c0ef162b5')),
    ('ptp-large-files', u32(1)),
    ('rear-cam-offset-from-center', bytes.fromhex('b7a10000365400005b0b0000e803000000000000')),
    ('sandman-support', u32(1)),
    ('side-button-location', bytes.fromhex('74c60b00d22111001eb5040056d902001027000001000000')),
    ('siri-gesture', u32(1)),
    ('supports-avatars', b''),
    ('supports-burnin-mitigation', u32(1)),
    ('supports-camera-button', u32(1)),
    ('supports-gray-dimming', b''),
    ('supports-maps-optical-heading', b''),
    ('supports-personal-translator', u32(1)),
    ('thin-bezel', u32(1)),
    ('udid-version', u32(2)),
    ('ui-background-quality', u32(100)),
    ('ui-pip', u32(1)),
    ('ui-weather-quality', u32(100)),
    ('unique-model', b'V68AP\x00'),
    ('volume-down-button-location', bytes.fromhex('74c60b00d2211100e6ce040000a901001027000000000000')),
    ('volume-up-button-location', bytes.fromhex('74c60b00d22111003ec4020000a901001027000000000000')),
    ('watch-companion', u32(1)),
    ('single-stage-boot', u32(1)),
    ('alisha', u32(1)),
    ('baseband-chipset', b'int2\0'),
    ('gps-capable', u32(1)),
    ('has-applelpm', u32(1)),
    ('low-power-wallet-mode', u32(1)),
    ('nfc-express', u32(1)),
    ('public-key-accelerator', u32(1)),
    ('supports-lotx', u32(1)),
    ('supports-recoveryos', u32(1)),
    ('wifi-chipset', b'proxima\0'),          # the radio chip iOS is shown: package/bt/Centauri.cpp
]
# An iPhone Duo has two built-in screens: display 0 is the outer one, exactly as Apple describes it. This phone has none, so the driver
# (package/NativeLegacyDisplay.cpp) offers one that is never lit.
DUO_OUTER_DISPLAY = [
    ('camera-button-location', bytes.fromhex('74c60b00d221110069400b00d09b02001027000001000000')),
    ('chrome-identifier', b'com.apple.dt.devicekit.chrome.phone15\x00'),
    ('display-corner-radius', bytes.fromhex('0000a0400000a04000006c4200006c42')),
    ('display-rotation', u32(0)),
    ('display-scale', u32(3)),
    ('framebuffer-identifier', b'1C896A2B-F0D7-405C-8D0F-66E4B80AD044\x00'),
    ('front-cam-offset-from-center', bytes.fromhex('66bc000010770000560e0000e803000000000000')),
    ('has-prox', u32(1)),
    ('rear-cam-offset-from-center', bytes.fromhex('51aa0000c41f0000821e0000e803000000000000')),
    ('side-button-location', bytes.fromhex('74c60b00d22111001eb5040056d902001027000001000000')),
    ('special-region-0-corner-curve', b'circular\x00'),
    ('special-region-0-frame', bytes.fromhex('00e095440000b0420000de420000de42')),
    ('special-region-0-type', b'Jindo\x00'),
    ('special-regions-count', u32(1)),
    ('surface-type', u32(1)),
    ('volume-down-button-location', bytes.fromhex('74c60b00d2211100e6ce040000a901001027000000000000')),
    ('volume-up-button-location', bytes.fromhex('74c60b00d22111003ec4020000a901001027000000000000')),
]
# Display 1 is the inner one: this phone's two panels, with no camera inside the picture (it is in the bezel) and the hinge as the fold.
DUO_INNER_DISPLAY = [
    ('camera-button-location', bytes.fromhex('8409180034e810008c220b00d09b02001027000001000000')),
    ('chrome-identifier', b'com.apple.dt.devicekit.chrome.phone14\x00'),
    ('display-corner-radius', bytes.fromhex('00005c4200005c4200005c4200005c42')),
    ('display-rotation', u32(270)),
    ('display-scale', u32(3)),
    ('framebuffer-identifier', b'BF0DC480-5EE2-4EC1-B02B-C75E94759832\x00'),
    ('front-cam-offset-from-center', bytes.fromhex('a617010066bc0000560e0000e803000000000000')),
    ('has-prox', u32(0)),
    ('rear-cam-offset-from-center', bytes.fromhex('58c0000051aa0000da070000e803000000000000')),
    ('side-button-location', bytes.fromhex('8409180034e810004197040056d902001027000001000000')),
    ('special-region-0-frame', struct.pack('<4f', 0, 1377, 1892, 0)),
    ('special-region-0-type', b'Fold\0'),
    ('special-regions-count', u32(1)),
    ('surface-type', u32(2)),
    ('volume-down-button-location', bytes.fromhex('8409180034e8100012b2040000a901001027000000000000')),
    ('volume-up-button-location', bytes.fromhex('8409180034e810006aa7020000a901001027000000000000')),
]


def identity_values(profile):
    """Product identity only; Qualcomm hardware nodes are built separately.

    The V68 ABI string describes the supplied reference userspace. Generating
    this tree does not qualify that userspace for execution on SM8350.
    """
    if profile == 'iPhone18,2':
        return MODEL, TARGET_TYPE, list(PRODUCT)
    if profile != 'iPhone19,4':
        raise ValueError('Unsupported identity profile: ' + profile)
    return b'iPhone19,4\0', b'V68\0', [
        ('product-name', b'iPhone Duo\0'),
        ('product-description', b'iPhone Duo\0'),
        ('artwork-device-idiom', b'phone\0'),
        ('artwork-device-subtype', struct.pack('<I', 2034)),
        ('artwork-scale-factor', struct.pack('<I', 3)),
        ('artwork-display-gamut', b'P3\0'),
        ('artwork-dynamic-displaymode', b'0\0'),
        ('compatible-device-fallback', b'iPhone18,3\0'),
        ('sub-product-type', b'iPhone19,4\0'),
        ('partition-style', b'iOS\0'),
        ('app-macho-architecture', b'arm64e.x1\0'),
        *DUO_PRODUCT,
    ]
# Apple's names are volup|voldown|hold|ringeren; zeta has no ring/action switch.
BUTTON_NAMES = b'volup\0voldown\0hold\0'
# The stock V54AP tree's /buttons home-button-type: 2 is no Home button (Face ID, swipe-up home gesture). MobileGestalt
# reads it; absent, iOS treats the phone as a Home-button model ("Press Home to open").
HOME_BUTTON_TYPE = 2
# The stock vendor image's GPU firmware as GpuPowerProbe pins it: a660_gmu.bin (55256 bytes, ZetaGmu.c), a660_sqe.fw and
# a660_zap.elf (the zap .mdt with its .b00-.b02 segments at their file offsets).
GPU_FIRMWARE = {'zeta-gpu-gmu': ('a660_gmu.bin', '6bb9360a1601253a86ee3ae1b9b916f5f1832a72d55e9b8573567f1740c94e2b'),
                'zeta-gpu-sqe': ('a660_sqe.fw', 'f911a4badf7b56719cb130492bc39f9edb85335f54e8b4983b5c67eb9e6204bb'),
                'zeta-gpu-zap': ('a660_zap.elf', '91da096c2e3c845d8d254cbc451c5f12662146d4a72a5a81a824d5269d4fa6e6')}


def node(name, properties=(), children=()):
    properties = [('name', name.encode() + b'\0'), *properties]
    result = struct.pack('<II', len(properties), len(children))
    for key, data in properties:
        result += struct.pack('<32sI', key.encode(), len(data))
        result += data + bytes(-len(data) % 4)
    return result + b''.join(children)


def apple_nodes(data, *names):
    """{name: {property: bytes}} of the named nodes of Apple's own device tree."""
    found = {}
    def walk(offset):
        count, children = struct.unpack_from('<II', data, offset); offset += 8; properties = {}
        for _ in range(count):
            key = data[offset:offset+32].split(b'\0')[0].decode(); size = struct.unpack_from('<I', data, offset+32)[0] & 0x7fffffff
            properties[key] = data[offset+36:offset+36+size]; offset += 36 + (size + 3 & ~3)
        name = properties.get('name', b'').rstrip(b'\0').decode(errors='replace')
        if name in names: found[name] = properties
        for _ in range(children): offset = walk(offset)
        return offset
    walk(0)
    if set(names) - set(found): raise SystemExit(f"Apple's device tree has no {set(names) - set(found)}")
    return found


# The most light the Duo 2's panels give at the top of stock's slider (ZetaBacklight.cpp has the same number).
PANEL_NITS = 680


def backlight(path):
    """/backlight for AppleARMBacklight (ZetaBacklight.cpp): the iPhone Duo's own settings of its main screen, with these
    panels' limits. On the Duo the screen's settings sit under core-brightness and its display processor takes the brightness;
    here the framebuffer does, so the word that names the processor stays out."""
    nodes = apple_nodes(path.read_bytes(), 'backlight', 'brightness-primary')
    values = {**nodes['backlight'], **nodes['brightness-primary']}
    for key in ('name', 'device_type', 'AAPL,phandle', 'dcp-brightness-node', 'display-id'): values.pop(key, None)
    values['user-accessible-max-nits'] = struct.pack('<I', PANEL_NITS << 16)
    values['edr-max-nits'] = struct.pack('<f', PANEL_NITS)
    # What each place of the slider means in nits. iOS bends the upper half of the Duo's curve down to the screen's limit as below
    # (_DisplayCreateWithCapabilitiesAndID); what comes out is fitted to these panels, the lower half stays the Duo's.
    curve = struct.unpack('<%df' % (len(values['slider-mapping']) // 4), values['slider-mapping']); middle = len(curve) // 2
    limit, = struct.unpack('<I', nodes['brightness-primary']['user-accessible-max-nits']); limit /= 65536
    bent = [v * (1 + (i - middle) / (len(curve) - middle - 1) * (limit / curve[-1] - 1)) if i >= middle else v for i, v in enumerate(curve)]
    low = bent[middle]; fitted = [low + (v - low) * (PANEL_NITS - low) / (limit - low) if i > middle else v for i, v in enumerate(bent)]
    if fitted != sorted(fitted): raise SystemExit("the slider's curve is not rising")
    values['backlight-marketing-table'] = struct.pack('<%dI' % len(fitted), *(round(v * 65536) for v in fitted))
    return node('backlight', [('device_type', b'backlight\0'), *sorted(values.items())])


def local_mac(seed, radio):
    """A stable locally administered unicast MAC (bit 1 set, bit 0 clear) for one radio of this board."""
    digest = bytearray(hashlib.sha256(b'zeta ' + radio.encode() + struct.pack('<Q', seed)).digest()[:6])
    digest[0] = (digest[0] & 0xfc) | 0x02
    return bytes(digest)


def local_serial(seed):
    """This phone's serial number: twelve letters like Apple's, but beginning with ZETA, so that it is no Apple phone's."""
    n = int.from_bytes(hashlib.sha256(b'zeta serial ' + struct.pack('<Q', seed)).digest()[:8], 'little')
    letters = '0123456789CDFGHJKLMNPQRTVWXY'            # those Apple uses
    return 'ZETA' + ''.join(letters[n // 28 ** i % 28] for i in range(8))


def battery_serials(seed, phone):
    """The two battery packs' serial numbers, in the form iOS reads: 18 letters, of which the fourth to sixth are the day of making (days
    since 1970, base 34 without I and O). The packs do not tell that day. The phone's own serial number has the year and the week in which
    the phone was made (the two pairs of digits after its first seven letters): the Monday of that week. Without one, the day on which this phone went on sale."""
    import datetime, re
    day = datetime.date(2021, 10, 21); found = re.fullmatch(r'[0-9A-Z]{7}(2[0-4])([0-5]\d)[0-9A-Z]{3}', phone or '')
    if found and 1 <= int(found[2]) <= 52: day = datetime.date.fromisocalendar(2000 + int(found[1]), int(found[2]), 1)
    digits, days, code = '0123456789ABCDEFGHJKLMNPQRSTUVWXYZ', (day - datetime.date(1970, 1, 1)).days, ''
    for _ in range(3): code = digits[days % 34] + code; days //= 34
    rest = lambda i: hashlib.sha256(b'zeta battery %d ' % i + struct.pack('<Q', seed)).digest()
    return b''.join(('ZTA' + code + ''.join(digits[b % 34] for b in rest(i)[:12])).encode() + b'\0' for i in range(2))


def text32(value):
    return value.encode().ljust(32, b'\0')


def empty_nvram_proxy():
    """A fresh volatile CHRP bank for upstream IODTNVRAM, with no controller."""
    def header(name, size):
        raw = bytearray(struct.pack('<BBH12s', 0x70, 0, size // 16, name))
        checksum = sum(raw)
        while checksum > 255:
            checksum = (checksum & 255) + (checksum >> 8)
        raw[1] = checksum
        return raw

    image = bytearray(8192)
    image[:16] = header(b'nvram', 32)
    image[32:48] = header(b'common', 16 + 2048)
    free_at = 32 + 16 + 2048
    image[free_at:free_at + 16] = header(b'free', len(image) - free_at)
    struct.pack_into('<I', image, 16, zlib.adler32(image[20:]))
    return [('nvram-bank-size', struct.pack('<I', len(image))),
            ('nvram-bank-count', struct.pack('<I', 1)),
            ('nvram-current-bank', struct.pack('<I', 0)),
            ('nvram-proxy-data', bytes(image))]


def filesystems(blocks, template='/private/var/'):
    """/filesystems in the stock tree's format, with one ephemeral Data entry.

    The entry copies the iPhone18,2 tree's ephemeral-diag-data-vol except for the size and, when given,
    the template directory that mount(8) copies into the new tmpfs. No os_env_type:
    mount(8) then does not require a Data role volume in the boot container. The kernel publishes the
    entries as vfs.generic.apfs.edt_fstab (UniXNU XNU_EDT_FSTAB)."""
    u32 = lambda value: struct.pack('<I', value)
    data = node('ephemeral-data-vol', [
        ('vol.fs_file', b'/private/var\0'),
        ('vol.fs_type', b'rw\0'),
        ('vol.fs_mntopts', b'nosuid,nodev,size=%d,template=%s\0' % (blocks, template.encode())),
        ('vol.fs_name', b'Data\0'),
        ('vol.fs_ephemeral', b''),
        ('vol.fs_passno', u32(2)),
        ('vol.fs_mntorder', u32(0))])
    return node('filesystems', [('e-apfs', u32(1))], [node('fstab', [('max_fs_entries', u32(1))], [data])])


def persistent_filesystems():
    """Describe the existing owner-mounted root and separate persistent APFS Data.

    Requires the XNU_EDT_FSTAB mounted-Data bridge. os_env_type stays omitted:
    this owner layout has separate root/Data containers, not Apple's volume group.
    /chosen/osenvironment still names the main OS independently.
    """
    u32 = lambda value: struct.pack('<I', value)
    entries = []
    for name, path, mode, opts, role, order in (
        ('system-vol', '/', 'ro', 'ro', 1, 0),
        ('data-vol', '/private/var', 'rw', 'rw,nosuid,nodev', 64, 1),
    ):
        entries.append(node(name, [
            ('vol.fs_file', path.encode() + b'\0'),
            ('vol.fs_type', mode.encode() + b'\0'),
            ('vol.fs_mntopts', opts.encode() + b'\0'),
            ('vol.fs_role', u32(role)),
            ('vol.fs_passno', u32(0)),
            ('vol.fs_mntorder', u32(order)),
        ]))
    return node('filesystems', [('e-apfs', u32(1))], [
        node('fstab', [('max_fs_entries', u32(len(entries)))], entries)])


def check_board_tree():
    """Compare the constants with the stock tree when it is there (scripts/make-zeta-dtb.py builds it)."""
    if not DTB.is_file():
        return
    def get(path, prop):
        result = subprocess.run(['fdtget', '-t', 'x', str(DTB), path, prop], capture_output=True, text=True)
        return [int(word, 16) for word in result.stdout.split()]
    gic = '/soc/interrupt-controller@17a00000'
    expected = {
        (gic, 'reg'): [GIC_DIST, GIC_DIST_SIZE, GIC_REDIST, GIC_REDIST_SIZE],
        (gic, 'redistributor-stride'): [0, GIC_REDIST_STRIDE],
        ('/soc/timer', 'clock-frequency'): [TIMEBASE],
        **{(f'/cpus/cpu@{reg:x}', 'reg'): [0, reg] for reg in CPU_REGS},
    }
    for (path, prop), value in expected.items():
        if get(path, prop) != value:
            raise SystemExit(f'{DTB.name}: {path} {prop} is not {[hex(v) for v in value]}')


def main(argv=None, *, default_identity='iPhone18,2'):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, default=ROOT / 'build/zeta/boot/kernel.macho.adt')
    parser.add_argument('--identity-profile', choices=['iPhone18,2', 'iPhone19,4'], default=default_identity,
                        help='Product identity; V68 is the iOS 27 reference profile, not CPU compatibility proof')
    parser.add_argument('--dram-size', type=lambda value: int(value, 0), required=True,
                        help=f'board.toml [payload] dram_size; must be {DRAM_SIZE:#x}')
    parser.add_argument('--owned-memory-size', type=lambda value: int(value, 0), default=None,
                        help='Explicit DarwinBoot contiguous window request, 256 MiB..8 GiB in 2 MiB steps')
    parser.add_argument('--root-match-volume-uuid', default=None,
                        help='/chosen/root-matching: select the root by the UUID of an IOMedia')
    parser.add_argument('--phone-serial', default='', help='the serial number the phone gives in fastboot')
    parser.add_argument('--unique-chip-id', type=lambda value: int(value, 16), default=None,
                        help='/chosen/unique-chip-id (8 bytes) and --chip-id (4 bytes) seed XNU IOPlatformUUID; software seeds')
    parser.add_argument('--chip-id', type=lambda value: int(value, 16), default=None)
    parser.add_argument('--cpu-regs', default=','.join(hex(reg) for reg in CPU_REGS),
                        help='Comma-separated /cpus reg values (MPIDR Affinity1 numbering), boot CPU 0 first; '
                             'zeta has the eight of the stock tree. More than one adds /psci')
    parser.add_argument('--psci-method', choices=['smc', 'hvc'], default='smc', help='/psci method (stock tree: smc)')
    parser.add_argument('--sandbox-profiles', type=Path,
                        help="/chosen/sandbox-profiles-ios27: iOS's sandbox profiles, from the kernel of the user's own IPSW")
    parser.add_argument('--apple-device-tree', type=Path,
                        help="the iPhone Duo's own device tree from the user's IPSW, decoded: its brightness settings")
    parser.add_argument('--packed-data-ramdisk', action='store_true',
                        help='PackedRAMDisk placeholder: DarwinBoot hands validated DBRDISK1 extents to the sparse block driver')
    parser.add_argument('--data-ramdisk', action='store_true', help='RAMDisk placeholder for a dense scratch Data seed')
    parser.add_argument('--persistent-data', action='store_true',
                        help='The Data disk keeps its writes across boots: no ephemeral-storage')
    parser.add_argument('--trust-cache', action='store_true', help='TrustCache placeholder')
    parser.add_argument('--persistent-data-fstab', action='store_true',
                        help='describe the already owner-mounted root and persistent APFS Data; requires updated XNU_EDT_FSTAB')
    parser.add_argument('--ephemeral-data-blocks', type=int, default=None,
                        help='/filesystems/fstab with one ephemeral Data entry: mount(8) builds /private/var as a '
                             'tmpfs of this many 512-byte blocks from the root volume\'s /private/var')
    parser.add_argument('--ephemeral-data-template', default='/private/var/',
                        help='directory on the root volume copied into the ephemeral Data tmpfs (default /private/var/; '
                             'its staged_system_apps alone is 1.1 GB)')
    parser.add_argument('--csr-config', type=lambda value: int(value, 0), default=None,
                        help='/chosen/asmb lp-sip0: the CSR flags of a kernel built with XNU_APFS_CSR (lp-sip1 stays 0). '
                             'Without it csr_config is 0, full SIP')
    parser.add_argument('--gpu-firmware', type=Path, default=None,
                        help='a directory with the stock vendor image\'s a660_gmu.bin, a660_sqe.fw and a660_zap.elf: /chosen '
                             'zeta-gpu-gmu, -sqe and -zap for GpuPowerProbe modes 7 and 9. Proprietary; local builds only, never CI')
    parser.add_argument('--text-fixup', action='append', default=[],
                        help='/chosen/text-fixups entry <file name>,<hex file offset>,<hex original>,<hex replacement> (repeatable, '
                             'at most 32): signed text the kernel changes after page validation, as text-fixup0..7 without '
                             'the boot-argument space')
    parser.add_argument('--ios27-text-fixups', type=Path,
                        help='explicit NUL descriptor file for /chosen/text-fixups-ios27; requires the separately compiled '
                             'default-off XNU_IOS27_TEXT_FIXUPS profile, preserves the ordinary32-entry mechanism')
    parser.add_argument('--ipad-identity', action='store_true', help=argparse.SUPPRESS)
    args = parser.parse_args(argv)
    if args.persistent_data_fstab and (not args.persistent_data or args.ephemeral_data_blocks is not None):
        parser.error('--persistent-data-fstab requires --persistent-data and excludes --ephemeral-data-blocks')
    if args.ipad_identity:
        parser.error('zeta targets an iPhone identity; remove ipad_identity from board.toml [payload.adt]')
    if args.ephemeral_data_blocks is not None and not 0 < args.ephemeral_data_blocks < 1 << 32:
        parser.error('--ephemeral-data-blocks must be a positive 32-bit block count')
    if not (args.ephemeral_data_template.startswith('/') and args.ephemeral_data_template.endswith('/')
            and ',' not in args.ephemeral_data_template):
        parser.error('--ephemeral-data-template must be an absolute directory path ending in / without commas')
    if args.dram_size != DRAM_SIZE:
        parser.error(f'--dram-size must be {DRAM_SIZE:#x}, the DRAM range measured on the phone')
    if args.csr_config is not None and not 0 <= args.csr_config < 1 << 32:
        parser.error('--csr-config must fit 32 bits')
    if (args.unique_chip_id is None) != (args.chip_id is None):
        parser.error('--unique-chip-id and --chip-id must be supplied together')
    if args.unique_chip_id is not None and not (0 < args.unique_chip_id < 1 << 64 and 0 < args.chip_id < 1 << 32):
        parser.error('--unique-chip-id must fit 8 bytes and --chip-id 4 bytes, both nonzero')
    if args.owned_memory_size is not None and (
            not 0x10000000 <= args.owned_memory_size <= 0x200000000 or args.owned_memory_size % 0x200000):
        parser.error('Owned memory must be 256 MiB to 8 GiB, aligned to 2 MiB')
    try:
        cpu_regs = [int(value, 0) for value in args.cpu_regs.split(',')]
    except ValueError:
        parser.error('--cpu-regs must be integers')
    if not cpu_regs or cpu_regs[0] != 0 or len(set(cpu_regs)) != len(cpu_regs) or not set(cpu_regs) <= set(CPU_REGS):
        parser.error(f'--cpu-regs: distinct values from {",".join(hex(reg) for reg in CPU_REGS)}, boot CPU 0 first')
    if len(args.text_fixup) > 32 or any(len(f) >= 160 or f.count(',') != 3 for f in args.text_fixup):
        parser.error('--text-fixup: at most 32 entries of 4 comma-separated fields, each under 160 characters')
    ios27_text_fixups = None
    if args.ios27_text_fixups is not None:
        from zeta_text_fixups import parse_table
        try:
            ios27_text_fixups = args.ios27_text_fixups.read_bytes()
            if ios27_text_fixups[:4] != b'ZTFX': parse_table(ios27_text_fixups)   # the compact table: the kernel checks it
        except (OSError, ValueError, UnicodeError) as error:
            parser.error('--ios27-text-fixups: ' + str(error))
    check_board_tree()
    identity_model, identity_target, identity_product = identity_values(args.identity_profile)

    cpus = [node('cpu%d' % index, [('state', b'running\0' if index == 0 else b'waiting\0'),
                                   ('reg', struct.pack('<I', reg)),
                                   # SM8350: four Cortex-A55, then three Cortex-A78 and a Cortex-X1
                                   ('cluster-type', b'E\0' if reg < 0x400 else b'P\0'),
                                   ('device_type', b'cpu\0'), ('compatible', CPU_COMPATIBLE),
                                   ('timebase-frequency', struct.pack('<I', TIMEBASE))])
            for index, reg in enumerate(cpu_regs)]
    ramdisk = args.data_ramdisk or args.packed_data_ramdisk
    gpu_firmware = []
    for key, (name, digest) in GPU_FIRMWARE.items() if args.gpu_firmware else ():
        data = (args.gpu_firmware / name).read_bytes()
        if hashlib.sha256(data).hexdigest() != digest:
            parser.error(name + ' is not the stock Surface Duo 2 firmware')
        gpu_firmware.append((key, data))
    tree = node('device-tree', [
        # IODTPlatformExpert derives hw.product/hw.machine from root model.
        # Target metadata remains separate from the real compatible strings;
        # hw.model/hw.target provider readouts need runtime identity validation.
        ('model', identity_model),
        ('target-type', identity_target),
        *([('target-sub-type', b'V68AP\0')] if args.identity_profile == 'iPhone19,4' else []),
        # hw.model and hw.target are the first name here (V68AP); CoreMotion and others choose the iPhone Duo's settings by it.
        ('compatible', (b'V68AP\0iPhone19,4\0' if args.identity_profile == 'iPhone19,4' else b'') + BOARD_COMPATIBLE),
        # What an iPhone's boot loader fills in: the processor's name, and from the factory's records the serial number, where it was
        # sold and the part number. The latter are this phone's own, in the same form.
        *([('platform-name', text32('t8160')), ('manufacturer', b'Apple Inc.\0'),
           ('region-info', text32('LL/A')), ('model-number', text32('ZETA2')),
           *([('serial-number', text32(local_serial(args.unique_chip_id)))] if args.unique_chip_id is not None else [])]
          if args.identity_profile == 'iPhone19,4' else []),
        ('#address-cells', struct.pack('<I', 2)),
        ('#size-cells', struct.pack('<I', 2)),
    ], [
        node('chosen', [('random-seed', os.urandom(BOOTLOADER_ENTROPY_BYTES)),
                        # Without these XNU never publishes IOPlatformUUID and gethostuuid() blocks forever.
                        *([('unique-chip-id', struct.pack('<Q', args.unique_chip_id)), ('chip-id', struct.pack('<I', args.chip_id))]
                          if args.unique_chip_id is not None else []),
                        # MobileGestalt's Wi-Fi address reads /chosen/mac-address-wifi0 and, without it and without an sdio, wlan or
                        # marconi-wifi node, waits 5 s for an IONetworkController per question; lsd asks per app at first boot. zeta
                        # has no Wi-Fi driver, so both addresses are locally administered unicast ones derived from the platform seed.
                        *([(f'mac-address-{radio}', local_mac(args.unique_chip_id, radio)) for radio in ('wifi0', 'bluetooth0')]
                          if args.unique_chip_id is not None else []),
                        ('osenvironment', b'main\0'),
                        # names the folder of firmware made for this one phone: /private/preboot/<hash>/usr/standalone/firmware
                        ('boot-manifest-hash', BOOT_MANIFEST_HASH),
                        # the board and signing domain of the iPhone Duo's build manifest, and the switches of a phone as it is sold
                        *([('board-id', u32(0x0e)), ('security-domain', u32(1)), ('esdm-fuses', u32(0)), ('research-enabled', u32(0)),
                           ('security-mode-change-enable', u32(0)), ('software-behavior', bytes(16)),
                           # how the start was checked, by the names of the iPhone Duo's own tree; the start program's version is the IPSW's
                           ('image4-supported', b''), ('secureboot-key-scheme', b'rsa4096\0'), ('secureboot-certificate-format', b'im4c\0'),
                           ('cryptex1-key-scheme', b'rsa4096\0'), ('cryptex1-certificate-format', b'x509\0'),
                           ('effective-security-mode-ap', u32(1)), ('effective-production-status-sep', u32(0)), ('development-cert', u32(0)),
                           ('mix-n-match-prevention-status', u32(0)), ('display-boot-rotation', u32(0)),
                           ('firmware-version', BOOT_FIRMWARE.ljust(256, b'\0')),
                           *([('mac-address-ethernet0', local_mac(args.unique_chip_id, 'ethernet'))]
                             if args.unique_chip_id is not None else [])]
                          if args.identity_profile == 'iPhone19,4' else []),
                        *([('zeta-battery-serials', battery_serials(args.unique_chip_id, args.phone_serial))] if args.unique_chip_id is not None else []),
                        # The time of day until iOS or the computer sets it (ZetaClock.inc): never before the image was made.
                        ('zeta-build-time', struct.pack('<q', int(os.environ.get('SOURCE_DATE_EPOCH') or time.time()))),
                        # Read by the kernel's text fixups (native-text-fixup.patch) before the text-fixup0..7 boot arguments.
                        *([('text-fixups', b''.join(f.encode() + b'\0' for f in args.text_fixup))] if args.text_fixup else []),
                        *([('text-fixups-ios27', ios27_text_fixups)] if ios27_text_fixups is not None else []),
                        *([('sandbox-profiles-ios27', args.sandbox_profiles.read_bytes())] if args.sandbox_profiles else []),
                        # Bootloader contract read by ml_unsafe_kernel_text_init.
                        # This non-Apple platform does not enable Apple CTRR.
                        ('kernel-ctrr-to-be-enabled', struct.pack('<I', 0)),
                        # Security status of a dev-fused, undemoted board (0,0,1,1), as sheng sets for its identity.
                        ('certificate-production-status', struct.pack('<I', 0)),
                        ('effective-production-status-ap', struct.pack('<I', 0)),
                        ('certificate-security-mode', struct.pack('<I', 1)),
                        ('effective-security-mode-sep', struct.pack('<I', 1)),
                        *([('ephemeral-storage', struct.pack('<I', 1))] if ramdisk and not args.persistent_data else []),
                        *([('darwinboot-memory-size', struct.pack('<Q', args.owned_memory_size))] if args.owned_memory_size else []),
                        ('dram-base', struct.pack('<Q', DRAM_BASE)),
                        ('dram-size', struct.pack('<Q', args.dram_size)),
                        # Stock usb0 DWC3 aperture; firmware prepares the clocks/PHY.
                        ('unixnu,dwc3-console', struct.pack('<QQ', 0x0a600000, 0x100000)),
                        ('unixnu,qcom-usb0', struct.pack('<I', 1)),
                        # The iPhone18,2 tree selects sha2-384 in /chosen; it names the algorithm only.
                        ('crypto-hash-method', b'sha2-384\0'),
                        *([('root-matching', ('<dict><key>IOProviderClass</key><string>IOMedia</string>'
                                              '<key>IOPropertyMatch</key><dict><key>UUID</key><string>' +
                                              args.root_match_volume_uuid.upper() + '</string></dict></dict>\0').encode())]
                          if args.root_match_volume_uuid else []),
                        # Original AMFI, platform code only: enforcing, not relaxed.
                        ('amfi-only-platform-code', struct.pack('<I', 1)),
                        *gpu_firmware,
                        *empty_nvram_proxy()],
             [node('memory-map', ([('PackedRAMDisk' if args.packed_data_ramdisk else 'RAMDisk', bytes(16))] if ramdisk else []) +
                                 ([('TrustCache', bytes(16))] if args.trust_cache else [])),
              # Read by the original AppleImage4 at start-up; present and empty here.
              node('manifest-properties'),
              # The local boot policy's SIP words. iOS kernels have no CSR; XNU_APFS_CSR turns config_csr on
              # for the KDK APFS kext, so csr_bootstrap reads them.
              *([node('asmb', [('lp-sip0', struct.pack('<Q', args.csr_config)), ('lp-sip1', struct.pack('<I', 0))])]
                if args.csr_config is not None else [])]),
        *([filesystems(args.ephemeral_data_blocks, args.ephemeral_data_template)]
          if args.ephemeral_data_blocks is not None else []),
        *([persistent_filesystems()] if args.persistent_data_fstab else []),
        # An iPhone's data volume is of the kind "enhanced APFS": launchd starts spaceattributiond (iPhone Storage) only then.
        # The kernel mounts the volumes itself, so the table of what to mount is left out.
        *([node('filesystems', [('e-apfs', struct.pack('<I', 1))])]
          if args.identity_profile == 'iPhone19,4' and args.ephemeral_data_blocks is None and not args.persistent_data_fstab else []),
        node('cpus', children=cpus),
        *([node('psci', [('compatible', b'arm,psci-1.0\0'), ('method', args.psci_method.encode() + b'\0')])] if len(cpus) > 1 else []),
        # Suspend/resume is not implemented: keep the CPU from parking forever.
        # kern.maxvnodes, as sheng sets it: the kernel is built with CONFIG_VNODES=1024 (xsmall), so desiredvnodes clips to
        # 1024 and lsd's first-boot app scan filled the table ("vnode: table is full"; vnode jetsam killed the daemons in a
        # loop). XNU reads the value from /defaults before it clips; this is its own formula, memory/64K + 1024.
        node('defaults', [('sleep-disabled', struct.pack('<I', 1)), ('aod-max-mem', u32(0x12c)), ('ean-storage-present', b''),
                          ('kern.maxvnodes', struct.pack('<I', args.dram_size // 65536 + 1024))]),
        node('options', []),
        *([backlight(args.apple_device_tree)] if args.apple_device_tree else []),
        node('buttons', [('compatible', b'buttons\0'), ('device_type', b'buttons\0'), ('button-names', BUTTON_NAMES),
                         ('home-button-type', struct.pack('<I', HOME_BUTTON_TYPE))]),
        # The original AppleImage4 panics without a product node.
        node('product', [*identity_product, ('model', BOARD_MODEL)],
             [node('display%d' % n, display + [('display-index', u32(n))]) for n, display in enumerate((DUO_OUTER_DISPLAY, DUO_INNER_DISPLAY))] if args.identity_profile == 'iPhone19,4' else []),
        node('arm-io', [('device_type', b'arm-io\0'),
                        # the iPhone Duo's processor: SpringBoard, audiomxd, backboardd and others choose their settings by its generation
                        *([('compatible', b'arm-io,t8160\0'), ('soc-generation', b'H19\0')]
                          if args.identity_profile == 'iPhone19,4' else []),
                        ('#address-cells', struct.pack('<I', 2)),
                        ('#size-cells', struct.pack('<I', 2)),
                        ('ranges', struct.pack('<QQQ', 0, ARMIO_BASE, ARMIO_SIZE))],
             [node('intc', [('compatible', b'arm,gic-v3\0'),
                            ('reg', struct.pack('<4Q', GIC_DIST - ARMIO_BASE, GIC_DIST_SIZE,
                                                GIC_REDIST - ARMIO_BASE, GIC_REDIST_SIZE)),
                            ('redistributor-stride', struct.pack('<Q', GIC_REDIST_STRIDE))])]),
    ])
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(tree)
    print(f'zeta ADT: {len(tree)} bytes, {len(cpus)} CPUs, dram {DRAM_BASE:#x}+{args.dram_size:#x}, timebase {TIMEBASE}')


if __name__ == '__main__':
    main()
