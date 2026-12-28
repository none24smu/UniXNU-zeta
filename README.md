# iOS 27 on the Surface Duo 2

This repository builds one thing: **iOS 27.1 (24A94425, the iPhone19,4 version) for the Microsoft Surface Duo 2**, running on an
XNU kernel built from source, with the iPhone Duo's Home Screen across both panels
([how](docs/IPHONE-DUO.md)). It contains no Apple, Microsoft or Qualcomm files. You bring those; the build checks each one.

> **This erases the phone's data.** You need an unlocked bootloader, and a full partition dump to get back to Android.
> Only the data partition is written. The boot image runs from RAM, so a restart always leaves it.

## What works

| | |
| --- | --- |
| Boot, Home Screen in the iPhone Duo's layout, both displays | works; some widgets stay empty |
| Touch | works on most starts. On some the controller refuses the switch to multi-touch and touch stays dead until the next start |
| Graphics | Metal through Turnip (Adreno 660). The newest speed and drawing fixes are not in this repository yet |
| Buttons | power works; volume is untested |
| Folding | not yet: iOS always sees the phone open and held wide |
| Wi-Fi | finds networks. Joining, rejoining, sleep and "Forget This Network" work against a simulated network; no real router tried yet |
| Bluetooth | starts and scans as the iPhone Duo's own radio chip; pairing and sound are untested |
| AirDrop, Wi-Fi Aware | the radio side runs; never tried with a second device |
| Battery | both packs, with capacity and cycles, in Settings > Battery Health. The part check and the cell type are emulated |
| Sound, calls, camera, motion sensors, vibration | no |
| Stability | several system services crash and restart in the background |
| Passwords and keys | **not protected.** This phone has no Secure Enclave driver, so iOS's keychain is stored unencrypted. Do not use real accounts |

**State of this branch:** it is the source the phone's current kernel is built from. The steps below have not been run again from a fresh
clone since the last large update, and `ios/recipe.tar.xz` still describes the data volume from before it.

## What you need

- A Surface Duo 2 on bootloader 2023.501.53, and a partition dump of it (at least the files in `proprietary-files.txt`).
- `iPhone19,4_27.1_24A94425_Restore.ipsw`, from Apple.
- `Kernel_Debug_Kit_26.5.2_build_25F84.dmg` and the `.xip` of Xcode 26.5, from Apple's developer downloads (free account). Only the two SDKs
  inside Xcode are used; you do not need a Mac.
- A Linux computer with about 80 GB free and 8 GB of memory, Python 3.12 and these programs:
  - packages: `git gh clang lld llvm make gcc uuid-dev nasm mtools cpio p7zip-full acpica-tools device-tree-compiler fastboot fuse3
    python3-numpy python3-capstone python3-venv curl rsync xz-utils cmake ninja-build autoconf automake libtool bison flex m4 tcsh
    unifdef glslang-tools spirv-tools`
  - [`ipsw`](https://github.com/blacktop/ipsw) (3.1.739), [`UEFIExtract`](https://github.com/LongSoft/UEFITool/releases) (A75), and
    [`apfs-fuse`](https://github.com/sgan81/apfs-fuse) (commit `66b86bd`), all on your `PATH`

## Build

Clone this repository. Then, in the clone:

```sh
./build.py kdk   Kernel_Debug_Kit_26.5.2_build_25F84.dmg
./build.py sdk   Xcode_26.5.xip
./build.py compile                                  # the kernel, graphics plugin and shell; keep the .dmg until this is done
./build.py ipsw  iPhone19,4_27.1_24A94425_Restore.ipsw
./build.py firmware  path/to/partition-dump         # the UEFI firmware
./build.py finish                                   # the kernel
./build.py ios                                      # the iOS filesystem; phone in fastboot, or give --userdata-bytes
./build.py image                                    # out/boot.img
```

`compile` first builds the few programs a Mac would bring (Apple's linker, `mig` and so on) from their public sources, into
`inputs/linux`. To let GitHub's Macs compile instead, fork this repository, enable Actions in the fork, clone the fork, sign in
with `gh auth login` and run `./build.py compile --github`; that needs no Xcode.

Two folders come from your dump by hand, because their partitions differ in format:

- `inputs/gpu-firmware/` (required): `a660_gmu.bin`, `a660_sqe.fw` and `a660_zap.elf` from the vendor partition's `firmware/`.
  `a660_zap.elf` is `a660_zap.mdt` with its `.b00`-`.b02` parts written at their file offsets.
- `inputs/firmware/` (optional; for the battery, Wi-Fi and Bluetooth drivers): the files listed in `phone/firmware.sha256`, from the
  `image/` folder of the `dsp`, `modem` and `bluetooth` partitions.

## Install and start

```sh
fastboot flash userdata out/userdata.img            # erases the phone's data; about 16 minutes
./build.py log                                      # in a second terminal; leave it running
./build.py install                                  # about 15 minutes; restarts the phone three times and ends with iOS running
```

`install` can be interrupted: put the phone back into fastboot and run it again. The screen lights up by itself.
The first start after `install` takes longest, because iOS installs its own apps then.
`python3 scripts/zeta-shell.py --capture out/log screen now.png` saves a picture of the phone's screen, and
`python3 scripts/zeta-userspace-shell.py --capture out/log` opens a root shell inside iOS.

After that, every start is `./build.py log` and `./build.py boot` with the phone in fastboot (hold power and volume down). If the phone does not show up on USB within half a minute, hold power and volume down and start it again.

## How it fits together

| Folder | |
| --- | --- |
| `build.py` | every step above |
| `configs/`, `package/`, `drivers/`, `ci/` | the kernel: options, this phone's drivers, and the checks around the build |
| `scripts/` | tools the build calls: device tree, linking Apple's kernel extensions, USB log |
| `firmware/` | changes to the UEFI firmware, applied to pinned public sources |
| `ios/` | how to turn the IPSW into the installed filesystem, and the table that adapts iOS code to this processor |
| `phone/` | the files added to the data volume |
| `linux/` | compiling Apple's code without a Mac: the tools, and stand-ins for the ones Apple does not publish |
| `shell/` | the USB shell and the display and input helper |
| `image/` | kernel arguments, trust list and checksums |

The kernel is XNU 12377.121.6 with [UniXNU](https://github.com/none24smu/UniXNU)'s patches. iOS is Apple's, except that
instructions this processor does not have are replaced: in the shared cache and `launchd` when the filesystem is built, and
everywhere else as the kernel loads the code. `ios/recipe.tar.xz` only says which block of your IPSW goes where, and the result
is checked against the SHA-256 of the filesystem on the original phone.

**Is it the same build?** The filesystem and the compatibility table come out identical, byte for byte, and the build stops if they
do not. The kernel, plugin and firmware are compiled from the same pinned sources, so they differ only in build dates and folder
names. Each phone gets its own random device ID, kept in `inputs/chip-id`.

No binaries are offered for download: the kernel contains Apple's corecrypto, whose licence allows building it but not passing
it on. For the same reason, do not publish the images you build.
