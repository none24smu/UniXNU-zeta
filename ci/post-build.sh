#!/bin/bash
# Checks that this phone's own parts really are in the finished kernel. Runs in the UniXNU checkout.
set -euo pipefail
kernel=out/zeta/kernel/mach.development.bcm2837.unstripped.noctf
symbols=$(xcrun nm -j "$kernel")
missing=
for symbol in zeta_ssd_publish zeta_flash_disk_open zeta_panic_start zeta_panic_recorder zeta_sandbox_functions \
              zeta_watchdog_start ZetaSmcStart native_aks_keys native_touch_finger board_bt_start zeta_container_blocks native_ram_block_volume_seed \
              cs_ios27_text_fixup_parsed sysctl_edt_fstab native_owner_mkdir_gpu_path; do
  grep -qx "_$symbol" <<< "$symbols" || missing="$missing $symbol"
done
[ -z "$missing" ] || { echo "not in the kernel:$missing" >&2; exit 1; }
if grep -q "NativeRamBlockStart\|^_native_ram_block_publish$" <<< "$symbols"; then echo "the RAM disk is still in the kernel" >&2; exit 1; fi
