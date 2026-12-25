#!/bin/bash
# Runs in the UniXNU checkout before the kernel build. DEVICE_DIR is this repository.
set -euo pipefail
# Kernel changes of this device, applied after the ones UniXNU has.
cp "$DEVICE_DIR"/package/xnu/*.patch patches/xnu-12377/
python3 scripts/build-apfs-mldsa-12377.py --source "$RUNNER_TEMP/corecrypto-2026" --output "$RUNNER_TEMP/mldsa-prepared" --prepare-only
printf 'APFS_MLDSA_SOURCE=%s\n' "$RUNNER_TEMP/corecrypto-2026" >> "$GITHUB_ENV"
python3 "$DEVICE_DIR/scripts/check-zeta-cache-batch.py" --unixnu . --output "$RUNNER_TEMP/cache-batch-host"
printf 'XNU_ZETA_USER_CSSC=1\n' >> "$GITHUB_ENV"
printf 'XNU_ZETA_USER_JSCVT=1\n' >> "$GITHUB_ENV"
