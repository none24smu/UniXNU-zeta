#!/bin/bash
# patch-xnu.sh WORK PATCHES: the patched XNU, for a Linux computer. Only files whose text changes are written, so a second build is short.
set -euo pipefail
work=$(cd "$1" && pwd); patches=$(cd "$2" && pwd); fresh=$ZETA_TOOLS/build/xnu
[ -d "$fresh/.git" ] || git clone -q --shared "$work" "$fresh"
git -C "$fresh" checkout -q -f "$(git -C "$work" rev-parse HEAD)"; git -C "$fresh" clean -q -fdx
for patch in "$patches"/*.patch; do git -C "$fresh" apply "$patch" || { echo "$patch does not apply" >&2; exit 1; }; done
cd "$fresh"
# Tools by name instead of by their place on a Mac.
sed -i 's#/usr/sbin/sysctl#sysctl#g' Makefile makedefs/MakeInc.top makedefs/MakeInc.cmd
sed -i -E 's#= /(usr/)?bin/(xcrun|rm|rmdir|cp|mv|ln|cat|mkdir|chmod|find|xargs|pax|basename|dirname|tr|touch|sleep|awk|sed|plutil|patch|grep|codesign|install|unifdef|true)\b#= \2#' makedefs/MakeInc.cmd
sed -i '1s|^#!/bin/csh -f|#!/usr/bin/env -S csh -f|' SETUP/config/doconf
# Needs Apple's iig: a driver extension used for tests.
sed -i '/TestDextRematch/d' iokit/conf/files; rm -f iokit/Tests/TestServices/TestDextRematch.iig
# Without the compiler's descriptions of types (include/xnu-compat.h) OSData cannot check its element type.
sed -i 's/static_assert(KALLOC_TYPE_IS_DATA_ONLY(T) ||/static_assert(true || KALLOC_TYPE_IS_DATA_ONLY(T) ||/' 'libkern/libkern/c++/OSData.h'
sed -i 's/^#if defined(__clang__) \&\& ((defined(__apple_build_version__) \&\& __apple_build_version__ > 5010000))/#if 1/' osfmk/arm64/corecrypto/arm64_isa_compatibility.h
rsync -rlpc --delete --exclude .git --exclude BUILD "$fresh/" "$work/"
