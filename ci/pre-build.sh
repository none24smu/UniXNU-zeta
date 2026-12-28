#!/bin/bash
# Runs in the UniXNU checkout before the kernel build. DEVICE_DIR is this repository.
set -euo pipefail
# Room for the host to send many shell commands at once (files: zeta-shell.py put).
grep -q '^#define RECEIVE_BYTES 8192u$' scripts/native-dwc3-console.c
sed -i.orig 's/^#define RECEIVE_BYTES 8192u$/#define RECEIVE_BYTES 262144u/' scripts/native-dwc3-console.c && rm scripts/native-dwc3-console.c.orig
grep -q '^    // Firmware already set the board.s bootloader reason before handoff.$' scripts/native-dwc3-console.c
sed -i.orig 's/^    \(\/\/ Firmware already set the board.s bootloader reason before handoff.\)$/    extern void (*zeta_before_reset)(void);\n    if (zeta_before_reset) zeta_before_reset();\n    \1/' scripts/native-dwc3-console.c && rm scripts/native-dwc3-console.c.orig
cat "$DEVICE_DIR/package/Dwc3Reattach.inc" >> scripts/native-dwc3-console.c
# This phone's own kernel patches go after UniXNU's (the series is applied in name order).
for patch in "$DEVICE_DIR"/patches/xnu/*.patch; do cp "$patch" "patches/xnu-12377/zzzzzzzzzzzzzz-$(basename "$patch")"; done
# UniXNU's storage and crypto archive builders take this phone's SSD and SHA-256 code (package/, patches/xnu).
git apply "$DEVICE_DIR/patches/unixnu/build.patch"
cp "$DEVICE_DIR"/patches/unixnu/drivers/*.patch patches/drivers/
# UniXNU's key store hands the calls it does not know to this phone's (package/KeyStoreKeys.inc).
git -C drivers/NativeKeyStoreEvents checkout -q -f
git -C drivers/NativeKeyStoreEvents apply "$DEVICE_DIR/patches/unixnu/keystore/NativeKeyStoreEvents-calls.patch"
# Sends longer than the SPI engine's FIFO: the touch controller's switch to finger grids is one.
git -C drivers/NativeGeniSpi checkout -q -f
git -C drivers/NativeGeniSpi apply "$DEVICE_DIR/patches/unixnu/spi/NativeGeniSpi-long-sends.patch"
python3 scripts/build-apfs-mldsa-12377.py --source "$RUNNER_TEMP/corecrypto-2026" --output "$RUNNER_TEMP/mldsa-prepared" --prepare-only
printf 'APFS_MLDSA_SOURCE=%s\n' "$RUNNER_TEMP/corecrypto-2026" >> "$GITHUB_ENV"
python3 "$DEVICE_DIR/scripts/check-zeta-cache-batch.py" --unixnu . --output "$RUNNER_TEMP/cache-batch-host"
printf 'XNU_ZETA_USER_CSSC=1\n' >> "$GITHUB_ENV"
printf 'XNU_ZETA_USER_JSCVT=1\n' >> "$GITHUB_ENV"
