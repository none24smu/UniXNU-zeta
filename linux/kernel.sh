#!/bin/bash
# kernel.sh UNIXNU OUTPUT: compile the kernel on this Linux computer, with the steps of .github/workflows/kernel.yml.
# UNIXNU is a clone of the pinned UniXNU, OUTPUT the file to write.
set -euo pipefail
. "$(dirname "$0")/env.sh"; source=$(cd "$1" && pwd); output=$(realpath -m "$2"); repo=$(dirname "$ZETA_LINUX")
for sdk in "$ZETA_SDK_IOS/usr/include" "$ZETA_SDK_MACOS/System/Library/Frameworks/Kernel.framework/Headers/DriverKit"; do
  [ -d "$sdk" ] || { echo "missing $sdk, see README.md" >&2; exit 1; }
done
B=$ZETA_TOOLS/build; mkdir -p "$B/tmp"; U=$B/unixnu; export DEVICE_DIR=$U/device RUNNER_TEMP=$B/tmp GITHUB_ENV=$B/tmp/env; : > "$GITHUB_ENV"
commit=$(git -C "$source" rev-parse HEAD); [ -d "$U/.git" ] || git clone -q --shared "$source" "$U"
cd "$U"; git fetch -q "$source" "$commit"; git checkout -q -f "$commit"; git clean -q -fd patches scripts
[ ! -e drivers/NativeKeyStoreEvents/.git ] || git -C drivers/NativeKeyStoreEvents checkout -q -f
mkdir -p device; rsync -rlpc --delete --exclude /inputs --exclude /out --exclude .git "$repo/" device/
./unixnu defconfig zeta_defconfig -D "$DEVICE_DIR"
./unixnu fetch xnu libplatform libdispatch AvailabilityVersions libpthread corecrypto-2023 IOStorageFamily -D "$DEVICE_DIR"
[ -e drivers/NativeKeyStoreEvents/.git ] || git submodule update -q --init --depth 1 drivers/NativeKeyStoreEvents
# The build reads some headers from the Kernel Debug Kit: the file ./build.py kdk was given, instead of another download.
if [ -f "$ZETA_INPUTS/kdk-path" ]; then
  mkdir -p out/zeta/tree/.cache/kdk; ln -sfn "$(cat "$ZETA_INPUTS/kdk-path")" out/zeta/tree/.cache/kdk/Kernel_Debug_Kit_26.5.2_build_25F84.dmg
fi
bash "$DEVICE_DIR/ci/pre-build.sh"
python3 - <<'P'
p = 'scripts/build-xnu-12377.sh'; t = open(p).read(); a = t.index('for PATCH in'); b = t.index('done\n', a)+5
open(p, 'w').write(t[:a]+'bash "$ZETA_LINUX/patch-xnu.sh" "$WORK" "$PATCHES"\n'+t[b:])
P
set -a; . "$GITHUB_ENV"; set +a
./unixnu build kernel --jobs "${JOBS:-$(nproc)}"
bash "$DEVICE_DIR/ci/post-build.sh"
mkdir -p "$(dirname "$output")"; cp out/zeta/kernel/mach.development.bcm2837.unstripped.noctf "$output"
echo "the kernel is $output"
