#!/bin/bash
# userland.sh shell OUTPUT            compile the USB shell and the display and input helper on this Linux computer
# userland.sh gpu OUTPUT [UNIXNU]     the Metal plugin and its graphics driver; UNIXNU: a clone to take the pinned commit from
set -euo pipefail
export ZETA_USERLAND=1; . "$(dirname "$0")/env.sh"; repo=$(dirname "$ZETA_LINUX"); output=$(realpath -m "$2"); mkdir -p "$output"
[ -d "$ZETA_SDK_IOS/System/Library/Frameworks/CoreFoundation.framework" ] || { echo "missing $ZETA_SDK_IOS, see README.md" >&2; exit 1; }
case "$1" in
  shell)
    python3 "$repo/shell/build.py" --output "$output"
    python3 "$repo/shell/build-display-control.py" --output "$output/helper"; cp "$output/helper/"{display-control,zeta-orient} "$output/";;
  gpu)
    commit=ed9fd9af603c3b11ce0b98bc1dab458e607bd99e; U=$ZETA_TOOLS/build/unixnu-gpu
    [ -d "$U/.git" ] || git init -q "$U"
    git -C "$U" cat-file -e $commit 2>/dev/null || git -C "$U" fetch -q --depth 1 "${3:-https://github.com/none24smu/UniXNU.git}" $commit || git -C "$U" fetch -q --depth 1 https://github.com/none24smu/UniXNU.git $commit
    git -C "$U" checkout -q -f $commit; git -C "$U" remote add origin https://github.com/none24smu/UniXNU.git 2>/dev/null || true
    parts=(drivers/NativeAdreno drivers/NativeMetal drivers/NativeMobileDisplay kits/AdrenoPM4 kits/ArmSmmu4K)
    for part in "${parts[@]}"; do [ ! -e "$U/$part/.git" ] || { git -C "$U/$part" checkout -q -f; git -C "$U/$part" clean -q -fd; }; done
    git -C "$U" -c url.https://github.com/none24smu/UniXNU.git.insteadOf=https://github.com/UniXNU/NativeMetal.git submodule update -q --init --depth 1 "${parts[@]}"
    bash "$repo/scripts/ci-gpu-userland.sh" "$U" "$repo" "$output";;
  *) echo "usage: userland.sh shell|gpu OUTPUT" >&2; exit 1;;
esac
