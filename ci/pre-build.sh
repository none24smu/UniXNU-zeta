#!/bin/bash
# Runs in the UniXNU checkout before the kernel build. DEVICE_DIR is this repository.
set -euo pipefail
cat "$DEVICE_DIR/package/Dwc3Reattach.inc" >> scripts/native-dwc3-console.c
# This phone's own kernel patches go after UniXNU's (the series is applied in name order).
for patch in "$DEVICE_DIR"/patches/xnu/*.patch; do cp "$patch" "patches/xnu-12377/zzzzzzzzzzzzzz-$(basename "$patch")"; done
python3 scripts/build-apfs-mldsa-12377.py --source "$RUNNER_TEMP/corecrypto-2026" --output "$RUNNER_TEMP/mldsa-prepared" --prepare-only
printf 'APFS_MLDSA_SOURCE=%s\n' "$RUNNER_TEMP/corecrypto-2026" >> "$GITHUB_ENV"
python3 "$DEVICE_DIR/scripts/check-zeta-cache-batch.py" --unixnu . --output "$RUNNER_TEMP/cache-batch-host"
printf 'XNU_ZETA_USER_CSSC=1\n' >> "$GITHUB_ENV"
printf 'XNU_ZETA_USER_JSCVT=1\n' >> "$GITHUB_ENV"
